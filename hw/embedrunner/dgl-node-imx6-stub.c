/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "dgl-node.h"
void dgl_imx6_build(DglNodeMachineState *s, MachineState *machine, QDict *desc, QDict *boot)
{
    dgl_desc_fail("imx6q: this QEMU lacks FSL_IMX6 support");
}
