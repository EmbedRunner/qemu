/* Bounded board wiring, not an electrical model. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DGL_IMX6_GPIO_BOARD_H
#define DGL_IMX6_GPIO_BOARD_H
#include "hw/arm/fsl-imx6.h"

/* Create independent in-process CAN buses before realizing the SoC. */
CanBusState *dgl_imx6_can_bus(Object *owner, const char *name);
/* Connect LED observations and the GPIO6_31 active-low CAN2 supply gate. */
void dgl_imx6_gpio_board(Object *owner, FslIMX6State *soc);
#endif
