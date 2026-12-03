/*
 * NXP i.MX 95 MSI DeviceID remapper
 *
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * On the i.MX 95 the MSI glue between a PCIe-style controller (PCIe0, PCIe1,
 * NETC) and the GICv3 ITS does not pass the PCI requester ID on as the ITS
 * DeviceID. It forms
 *
 *     DeviceID = (controller ID << 6) | stream ID[5:0]
 *
 * (controller ID: 0 = PCIe0, 1 = NETC, 2 = PCIe1), where the stream ID comes
 * from a per-controller table (the NETC IERB LDID registers, the HSIO PCIe
 * requester-ID LUT). QEMU's ITS takes MemTxAttrs.requester_id as the DeviceID,
 * and PCI sets that to the raw requester ID, so the glue is modelled here.
 *
 * This is a helper, not a device. It owns an "upstream" container that a
 * host uses as the target of its devices' DMA: system memory at priority 0
 * and, at priority 1 over the ITS translation frame, an I/O region that
 * rewrites the requester ID of the MSI doorbell writes only. All other DMA
 * reaches system memory untouched.
 */

#ifndef IMX95_MSI_REMAP_H
#define IMX95_MSI_REMAP_H

#include "system/memory.h"

/*
 * Map a PCI requester ID to an ITS DeviceID. Return false when the controller
 * has no mapping for @rid; the MSI write is then dropped.
 */
typedef bool (*IMX95MSIRemapFn)(void *opaque, uint16_t rid, uint32_t *devid);

typedef struct IMX95MSIRemap {
    const char *host_name;      /* for tracing and logs */
    MemoryRegion upstream;      /* container: sysmem alias + doorbell */
    MemoryRegion sysmem;        /* alias of system memory, priority 0 */
    MemoryRegion doorbell;      /* ITS translation frame, priority 1 */
    hwaddr its_frame;           /* CPU address of the translation frame */
    IMX95MSIRemapFn map;
    void *opaque;
} IMX95MSIRemap;

/*
 * Initialise @r. @its_frame is the CPU physical address of the ITS
 * translation frame (the 64 KiB page holding GITS_TRANSLATER); it must be
 * where the guest's MSI addresses point. @owner owns the memory regions.
 */
void imx95_msi_remap_init(IMX95MSIRemap *r, Object *owner,
                          const char *host_name, hwaddr its_frame,
                          IMX95MSIRemapFn map, void *opaque);

/* The container a host's DMA address space (or inbound windows) targets. */
static inline MemoryRegion *imx95_msi_remap_upstream(IMX95MSIRemap *r)
{
    return &r->upstream;
}

#endif /* IMX95_MSI_REMAP_H */
