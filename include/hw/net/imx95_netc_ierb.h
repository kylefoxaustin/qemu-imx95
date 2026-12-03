/*
 * NXP i.MX 95 NETC IERB - integrated endpoint register block
 *
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef IMX95_NETC_IERB_H
#define IMX95_NETC_IERB_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX95_NETC_IERB "imx95.netc-ierb"
OBJECT_DECLARE_SIMPLE_TYPE(IMX95NetcIerb, IMX95_NETC_IERB)

#define IMX95_NETC_IERB_SIZE        0x10000

/* Function auxiliary registers (i.MX 95 RM, NETC IERB register descriptions). */
#define IMX95_IERB_EMDIOFAUXR       0x344
#define IMX95_IERB_T0FAUXR          0x444
#define IMX95_IERB_EFAUXR(n)        (0x3044 + 0x100 * (n))
#define IMX95_IERB_VFAUXR(n)        (0x4004 + 0x40 * (n))
#define IMX95_IERB_FAUXR_LDID_MASK  0xf

struct IMX95NetcIerb {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[IMX95_NETC_IERB_SIZE / 4];
};

/*
 * Local domain ID (LDID) of the NETC PCI function at @devfn on the NETC
 * integrated-endpoint bus, as programmed in its FAUXR register. The stream ID
 * the function's transactions carry is 0x20 | LDID. Returns false if @devfn is
 * not a function the model has an LDID register for (VFs are not modelled).
 */
bool imx95_netc_ierb_ldid(IMX95NetcIerb *s, uint8_t devfn, uint32_t *ldid);

#endif /* IMX95_NETC_IERB_H */
