/*
 * NXP i.MX 95 NETC IERB - integrated endpoint register block
 *
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The IERB (netc-blk-ctrl@4cde0000, "ierb" resource) holds per-function
 * configuration that Linux's netc_blk_ctrl driver programs at probe. The one
 * part this model acts on is the function auxiliary registers (xFAUXR): bits
 * [3:0] are the function's Local Domain ID (LDID), which the NETC puts in the
 * system-bus sideband for every transaction of the function and which forms
 * the stream ID (0x20 | LDID) the MSI glue turns into an ITS DeviceID.
 *
 * Every other register is plain storage that reads back what was written
 * (and reads as zero until written, as the stub it replaces did). The lock
 * state lives in the PRB (NETCRR/NETCSR at 0x4cdf0000), which stays a stub
 * that reads zero, so the driver's lock poll completes at once and writes
 * are never refused.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/pci/pci.h"
#include "migration/vmstate.h"
#include "hw/net/imx95_netc_ierb.h"

/* NETC PCI functions on the integrated-endpoint bus: devfn -> FAUXR. */
static int ierb_faux_offset(uint8_t devfn)
{
    switch (devfn) {
    case PCI_DEVFN(0x00, 0):
        return IMX95_IERB_EFAUXR(0);
    case PCI_DEVFN(0x08, 0):
        return IMX95_IERB_EFAUXR(1);
    case PCI_DEVFN(0x10, 0):
        return IMX95_IERB_EFAUXR(2);
    case PCI_DEVFN(0x18, 0):
        return IMX95_IERB_T0FAUXR;
    default:
        return -1;
    }
}

bool imx95_netc_ierb_ldid(IMX95NetcIerb *s, uint8_t devfn, uint32_t *ldid)
{
    int off = ierb_faux_offset(devfn);

    if (off < 0) {
        return false;
    }
    *ldid = s->regs[off / 4] & IMX95_IERB_FAUXR_LDID_MASK;
    return true;
}

static uint64_t ierb_read(void *opaque, hwaddr offset, unsigned size)
{
    IMX95NetcIerb *s = opaque;

    return s->regs[offset / 4];
}

static void ierb_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    IMX95NetcIerb *s = opaque;

    s->regs[offset / 4] = value;
}

static const MemoryRegionOps ierb_ops = {
    .read = ierb_read,
    .write = ierb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* Documented reset values of the FAUXR registers (RM, IERB). */
static void ierb_reset_hold(Object *obj, ResetType type)
{
    IMX95NetcIerb *s = IMX95_NETC_IERB(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[IMX95_IERB_EFAUXR(0) / 4] = 2;
    s->regs[IMX95_IERB_EFAUXR(1) / 4] = 3;
    s->regs[IMX95_IERB_EFAUXR(2) / 4] = 2;
    s->regs[IMX95_IERB_T0FAUXR / 4] = 1;
    s->regs[IMX95_IERB_VFAUXR(0) / 4] = 4;
    s->regs[IMX95_IERB_VFAUXR(1) / 4] = 5;
    s->regs[IMX95_IERB_VFAUXR(2) / 4] = 6;
    s->regs[IMX95_IERB_VFAUXR(3) / 4] = 7;
    s->regs[IMX95_IERB_VFAUXR(4) / 4] = 4;
    s->regs[IMX95_IERB_VFAUXR(5) / 4] = 5;
}

static void ierb_init(Object *obj)
{
    IMX95NetcIerb *s = IMX95_NETC_IERB(obj);

    memory_region_init_io(&s->iomem, obj, &ierb_ops, s, TYPE_IMX95_NETC_IERB,
                          IMX95_NETC_IERB_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_ierb = {
    .name = "imx95-netc-ierb",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, IMX95NetcIerb, IMX95_NETC_IERB_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void ierb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = ierb_reset_hold;
    dc->vmsd = &vmstate_ierb;
}

static const TypeInfo ierb_info = {
    .name          = TYPE_IMX95_NETC_IERB,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IMX95NetcIerb),
    .instance_init = ierb_init,
    .class_init    = ierb_class_init,
};

static void ierb_register_types(void)
{
    type_register_static(&ierb_info);
}

type_init(ierb_register_types)
