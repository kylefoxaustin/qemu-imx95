#!/usr/bin/env bash
# Run shell commands in the i.MX 95 Linux guest and collect their output
#
# Copyright (c) 2026, Schreibikus
#
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Boots the BSP Linux on the imx95-19x19-evk machine to an init=/bin/sh root
# shell on a throw-away qcow2 overlay of the disk image (the image itself is
# never written), runs the given commands over the serial console, prints each
# command's output between markers, then powers QEMU off.
#
# Usage:
#   guest-run.sh [--trace] [--share DIR] [--timeout SEC] [--qemu-arg ARG]...
#                -- 'cmd1' 'cmd2' ...
#
#   --trace        set IMX95_DPU_TRACE=1 (DPU register trace in trace.log)
#   --share DIR    expose host DIR in the guest at /mnt/host (virtio-9p-pci on
#                  the emulated PCIe root complex); mounted as the 2nd command
#   --timeout SEC  per-command timeout (default 120; boot wait is 120 s)
#   --qemu-arg ARG append ARG to the QEMU command line; repeat for several.
#                  The DPU's properties need the long -global form because
#                  the device type name contains a dot, for example
#                  --qemu-arg -global --qemu-arg \
#                  driver=imx95.dpu,property=blit-timing,value=on
#
# Environment (all required unless noted):
#   QEMU      path to qemu-system-aarch64
#   KERNEL    kernel Image
#   DTB       device tree blob
#   SM_ELF    System Manager (M33) ELF, loaded with cpu-num=6
#   DISK      raw root disk image (.wic); used read-only through an overlay
#   WORK      (optional) work directory, default: a new mktemp -d
#   DTC       (optional) dtc binary used by --share, default: dtc from PATH
#
# --share needs a DTB with the PCIe iommu-map removed and an identity msi-map
# (the SMMU is not modelled and the ITS keys on the raw requester ID; same
# patch as tests/pcie-9p/run.sh).  The script applies it to a copy of DTB.
#
# Outputs: $WORK/console.log (serial console), $WORK/trace.log (QEMU stderr).
# Exit status: non-zero if the shell prompt never appears or a command times out.
set -u

usage() { sed -n '/^# Usage:/,/^# Outputs/p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }

TRACE=0; SHARE=""; TMO=120; QARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --trace) TRACE=1; shift ;;
        --share) [ $# -ge 2 ] || usage; SHARE=$2; shift 2 ;;
        --timeout) [ $# -ge 2 ] || usage; TMO=$2; shift 2 ;;
        --qemu-arg) [ $# -ge 2 ] || usage; QARGS+=("$2"); shift 2 ;;
        -h|--help) usage 0 ;;
        --) shift; break ;;
        *) echo "unknown option: $1" >&2; usage ;;
    esac
done
[ $# -gt 0 ] || { echo "no commands given" >&2; usage; }

for v in QEMU KERNEL DTB SM_ELF DISK; do
    eval "val=\${$v:-}"
    [ -n "$val" ] || { echo "error: environment variable $v is required" >&2; exit 2; }
    [ -e "$val" ] || { echo "error: $v does not exist: $val" >&2; exit 2; }
done
[ -x "$QEMU" ] || { echo "error: QEMU is not executable: $QEMU" >&2; exit 2; }
if [ -n "$SHARE" ]; then
    [ -d "$SHARE" ] || { echo "error: --share directory missing: $SHARE" >&2; exit 2; }
    SHARE=$(cd "$SHARE" && pwd)
    DTC=${DTC:-dtc}
    command -v "$DTC" >/dev/null || { echo "error: --share needs dtc (set DTC)" >&2; exit 2; }
fi

WORK=${WORK:-$(mktemp -d)}
mkdir -p "$WORK"
rm -f "$WORK/qemu.pid"
# unix socket paths are limited to 107 bytes, WORK may be deeper than that
SOCKDIR=$(mktemp -d)
SOCK=$SOCKDIR/s
echo "work dir: $WORK" >&2

qemu-img create -q -f qcow2 -b "$DISK" -F raw "$WORK/ov.qcow2" || exit 2

if [ -n "$SHARE" ]; then
    "$DTC" -I dtb -O dts "$DTB" > "$WORK/evk.dts" 2>/dev/null
    python3 -I - "$WORK/evk.dts" "$WORK/patched.dts" <<'PYD' || exit 2
import sys, re
t = open(sys.argv[1]).read()
i = t.index('pcie@4c300000'); b = t.index('{', i)
depth, j = 0, b
while True:
    c = t[j]
    if c == '{': depth += 1
    elif c == '}':
        depth -= 1
        if depth == 0: break
    j += 1
body = t[b:j]
body = re.sub(r'\n\s*iommu-map(-mask)? = <[^;]*>;', '', body)
m = re.search(r'msi-map = <0x0 (0x[0-9a-f]+) ', body)
its = m.group(1) if m else '0x2c'
body = re.sub(r'msi-map = <[^;]*>;', f'msi-map = <0x0 {its} 0x0 0x10000>;', body)
open(sys.argv[2], 'w').write(t[:b] + body + t[j:])
PYD
    "$DTC" -I dts -O dtb -o "$WORK/patched.dtb" "$WORK/patched.dts" 2>/dev/null || exit 2
    DTB=$WORK/patched.dtb
fi

CMDS=('mount -t proc proc /proc; mount -t sysfs sys /sys')
if [ -n "$SHARE" ]; then
    CMDS+=('mkdir -p /mnt/host; mount -t 9p -o trans=virtio,version=9p2000.L hostshare /mnt/host; echo mount9p rc=$?')
fi
CMDS+=("$@")

EXTRA=()
if [ -n "$SHARE" ]; then
    EXTRA=(-device virtio-9p-pci,bus=imx95-pcie,fsdev=fs0,mount_tag=hostshare
           -fsdev "local,id=fs0,path=$SHARE,security_model=none")
fi
[ "$TRACE" = 1 ] && export IMX95_DPU_TRACE=1

"$QEMU" -M imx95-19x19-evk -m 3G -display none -pidfile "$WORK/qemu.pid" \
    -kernel "$KERNEL" -dtb "$DTB" \
    -append "console=ttyLP0,115200 cpuidle.off=1 root=/dev/mmcblk0p2 rw rootwait init=/bin/sh modprobe.blacklist=arm_smmuv3_pmu" \
    -device loader,file="$SM_ELF",cpu-num=6 \
    -drive if=none,format=qcow2,file="$WORK/ov.qcow2",id=mmc0 -device emmc,drive=mmc0 \
    "${EXTRA[@]}" "${QARGS[@]}" \
    -serial "unix:$SOCK,server=on,wait=off" -serial null \
    2> "$WORK/trace.log" &
QPID_BG=$!

kill_qemu() {
    local pid
    pid=$(cat "$WORK/qemu.pid" 2>/dev/null) || pid=$QPID_BG
    [ -n "$pid" ] && kill "$pid" 2>/dev/null
    wait "$QPID_BG" 2>/dev/null
}
trap kill_qemu EXIT

python3 -I - "$WORK" "$SOCK" "$TMO" "${CMDS[@]}" <<'PY'
import os, re, socket, sys, time

work, sockpath, tmo = sys.argv[1], sys.argv[2], int(sys.argv[3])
cmds = sys.argv[4:]
BOOT_TMO = 120

t0 = time.time()
sock = None
while time.time() - t0 < 30:
    try:
        sock = socket.socket(socket.AF_UNIX)
        sock.connect(sockpath)
        break
    except OSError:
        sock.close(); sock = None
        time.sleep(0.2)
if sock is None:
    print("error: serial socket never appeared", file=sys.stderr)
    sys.exit(3)
sock.settimeout(0.5)
log = open(os.path.join(work, "console.log"), "wb")
buf = b""

def pump():
    global buf
    try:
        d = sock.recv(65536)
    except socket.timeout:
        return True
    except OSError:
        return False
    if not d:
        return False
    log.write(d); log.flush()
    buf += d
    return True

def wait_for(rx, timeout):
    """Wait until regex rx matches in the unread buffer; return the text before it."""
    global buf
    end = time.time() + timeout
    while True:
        m = rx.search(buf)
        if m:
            before, buf = buf[:m.start()], buf[m.end():]
            return before.decode(errors="replace")
        if time.time() > end or not pump():
            return None

prompt = re.compile(rb"sh-[0-9.]+# ")
end = time.time() + BOOT_TMO
got = None
while time.time() < end:
    got = wait_for(prompt, 10)
    if got is not None:
        break
    try:
        sock.send(b"\n")
    except OSError:
        break
if got is None:
    print("error: shell prompt never appeared", file=sys.stderr)
    sys.exit(4)

done = re.compile(rb"CMD-DONE")
rc = 0
for i, c in enumerate(cmds):
    sock.send((c + "\nprintf 'CMD-%s\\n' DONE\n").encode())
    out = wait_for(done, tmo)
    print("----- cmd %d: %s -----" % (i, c))
    if out is None:
        print("(timeout after %d s)" % tmo)
        rc = 5
        break
    lines = out.replace("\r", "").split("\n")
    first = c.split("\n")[0][:20]
    print("\n".join(l for l in lines if "CMD-%s" not in l and first not in l))
    print("----- end cmd %d -----" % i)
    sys.stdout.flush()
    wait_for(prompt, 5)

try:
    sock.send(b"sync\nsync\n")
    time.sleep(1)
except OSError:
    pass
sys.exit(rc)
PY
RC=$?
kill_qemu
trap - EXIT
rm -f "$WORK/ov.qcow2"; rm -rf "$SOCKDIR"
exit $RC
