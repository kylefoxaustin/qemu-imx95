/*
 * NXP i.MX 95 MSI DeviceID remapper
 *
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * See include/hw/pci-host/imx95_msi_remap.h.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "hw/pci-host/imx95_msi_remap.h"
#include "trace.h"

#define ITS_FRAME_SIZE  0x10000

static MemTxResult imx95_msi_remap_read(void *opaque, hwaddr addr,
                                        uint64_t *data, unsigned size,
                                        MemTxAttrs attrs)
{
    IMX95MSIRemap *r = opaque;
    uint8_t buf[8] = {};
    MemTxResult res;

    res = address_space_read(&address_space_memory, r->its_frame + addr,
                             attrs, buf, size);
    *data = ldq_le_p(buf);
    return res;
}

static MemTxResult imx95_msi_remap_write(void *opaque, hwaddr addr,
                                         uint64_t data, unsigned size,
                                         MemTxAttrs attrs)
{
    IMX95MSIRemap *r = opaque;
    uint8_t buf[8];
    uint32_t devid;

    if (!r->map(r->opaque, attrs.requester_id, &devid)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: MSI write from requester ID 0x%04x has no "
                      "stream ID mapping, dropped\n",
                      r->host_name, attrs.requester_id);
        trace_imx95_msi_remap_drop(r->host_name, attrs.requester_id);
        return MEMTX_OK;
    }

    /* Every i.MX 95 DeviceID is 8 bits wide; MemTxAttrs holds 16. */
    assert(devid <= 0xff);
    trace_imx95_msi_remap(r->host_name, attrs.requester_id, devid);

    attrs.requester_id = devid;
    stq_le_p(buf, data);
    return address_space_write(&address_space_memory, r->its_frame + addr,
                               attrs, buf, size);
}

static const MemoryRegionOps imx95_msi_remap_ops = {
    .read_with_attrs = imx95_msi_remap_read,
    .write_with_attrs = imx95_msi_remap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

void imx95_msi_remap_init(IMX95MSIRemap *r, Object *owner,
                          const char *host_name, hwaddr its_frame,
                          IMX95MSIRemapFn map, void *opaque)
{
    r->host_name = host_name;
    r->its_frame = its_frame;
    r->map = map;
    r->opaque = opaque;

    memory_region_init(&r->upstream, owner, "imx95-msi-upstream", UINT64_MAX);
    memory_region_init_alias(&r->sysmem, owner, "imx95-msi-sysmem",
                             get_system_memory(), 0, UINT64_MAX);
    memory_region_add_subregion_overlap(&r->upstream, 0, &r->sysmem, 0);
    memory_region_init_io(&r->doorbell, owner, &imx95_msi_remap_ops, r,
                          "imx95-msi-doorbell", ITS_FRAME_SIZE);
    memory_region_add_subregion_overlap(&r->upstream, its_frame,
                                        &r->doorbell, 1);
}
