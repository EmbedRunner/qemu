/* i.MX6Q APBH DMA peripheral interface. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DGL_IMX6_APBH_H
#define DGL_IMX6_APBH_H

#include "hw/core/sysbus.h"

#define TYPE_DGL_IMX6_APBH "dgl-imx6-apbh"

/* Endpoint data is valid for the duration of a synchronous transfer call. */
typedef struct DglApbhEndpointOps {
    bool (*pio_write)(void *opaque, unsigned channel, unsigned word,
                      uint32_t value);
    bool (*transfer)(void *opaque, unsigned channel, bool to_ram,
                     uint8_t *data, size_t len);
    bool (*ready)(void *opaque, unsigned channel);
    bool (*ended)(void *opaque, unsigned channel);
    bool (*sense)(void *opaque, unsigned channel);
} DglApbhEndpointOps;

void dgl_apbh_attach(DeviceState *dev, const DglApbhEndpointOps *ops,
                     void *opaque);

#endif
