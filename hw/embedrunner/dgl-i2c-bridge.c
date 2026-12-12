/*
 * EmbedRunner I2C crossings (DGL-105.4, protocol v10): "dgl-i2c-bridge", an I2C
 * target on a QEMU controller's bus that stands for the native targets the
 * core attached to that controller.
 *
 * One bridge serves one bus, whose other targets are all native. It takes
 * part in every transfer to a 7-bit address, so the core sees (and traces)
 * the address byte even when no target answers it, as on a wire. It forwards
 * every bus operation of the controller as a sync I2cRequest on the slot's
 * crossing, from the vCPU that caused it, at the virtual time it happened;
 * the core runs it on the native targets and answers with the ACK/NACK or the
 * byte read:
 *
 *   address scan + START_SEND / START_RECV  -> StartWrite / StartRead (addr)
 *   send(byte)                               -> Write
 *   recv()                                   -> Read (ACKed by the next Read)
 *   NACK event                               -> Nack
 *   FINISH                                   -> Stop
 *
 * A repeated START without a new scan (QEMU's I2C core keeps the devices of
 * an open transfer) restarts the current address. General call (address 0)
 * and asynchronous transfers are not supported: the bridge does not answer
 * them and warns once on stderr.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "hw/i2c/i2c.h"
#include "dgl-node.h"

#define TYPE_DGL_I2C_BRIDGE "dgl-i2c-bridge"
OBJECT_DECLARE_SIMPLE_TYPE(DglI2cBridge, DGL_I2C_BRIDGE)

struct DglI2cBridge {
    I2CSlave parent;
    DglNodeMachineState *s;
    char *slot;
    DglPadRoute *route;
    bool connected;
    uint32_t crossing;          /* any I2C crossing of the slot: names its bus */
    int addr;                   /* address of the open transfer, -1: none */
};

static void dgl_i2c_apply(void *opaque, const DglEvent *ev)
{
    dgl_node_apply(opaque, ev);
}

/* Runs one operation on the core; returns the reply value (NACK / 0xff on failure). */
static uint32_t dgl_i2c_op(DglI2cBridge *b, uint32_t op, uint32_t data)
{
    DglNodeMachineState *s = b->s;
    uint32_t cpu = current_cpu ? current_cpu->cpu_index : 0;
    uint32_t fail = op == DGL_I2C_READ ? 0xff : 1;
    uint32_t result = fail;
    int rc;

    if (!s->link || b->addr < 0) {
        return fail;
    }
    if (b->route && op != DGL_I2C_DISCONNECT) {
        bool start = op == DGL_I2C_START_READ || op == DGL_I2C_START_WRITE;

        if (!dgl_i2c_pads_live(b->route) || (!start && !b->connected)) {
            return fail;
        }
        b->connected = op != DGL_I2C_STOP;
    }
    rc = dgl_link_i2c(s->link, cpu, b->crossing, op, data,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), &result, dgl_i2c_apply, s);
    if (rc != DGL_OK) {
        warn_report_once("dgl-node: I2C %s: operation %u failed (%d)", b->slot, op, rc);
        return fail;
    }
    return result;
}

/* Called while the causal mux/pad write still owns the BQL. */
void dgl_i2c_disconnect(DeviceState *bridge)
{
    DglI2cBridge *b = DGL_I2C_BRIDGE(bridge);

    if (b->connected) {
        b->connected = false;
        dgl_i2c_op(b, DGL_I2C_DISCONNECT, 0);
    }
}

/* Takes part in every non-broadcast transfer while QEMU scans the bus. */
static bool dgl_i2c_match_and_add(I2CSlave *candidate, uint8_t address, bool broadcast,
                                  I2CNodeList *current_devs)
{
    DglI2cBridge *b = DGL_I2C_BRIDGE(candidate);
    I2CNode *node;

    if (broadcast) {
        warn_report_once("dgl-i2c-bridge %s: general call (address 0) is not supported; "
                         "it is not acknowledged", b->slot);
        return false;
    }
    b->addr = address;
    node = g_new(I2CNode, 1);
    node->elt = candidate;
    QLIST_INSERT_HEAD(current_devs, node, next);
    return true;
}

static int dgl_i2c_event(I2CSlave *i2c, enum i2c_event event)
{
    DglI2cBridge *b = DGL_I2C_BRIDGE(i2c);

    switch (event) {
    case I2C_START_SEND:
        return dgl_i2c_op(b, DGL_I2C_START_WRITE, b->addr) ? 1 : 0;
    case I2C_START_RECV:
        return dgl_i2c_op(b, DGL_I2C_START_READ, b->addr) ? 1 : 0;
    case I2C_NACK:
        dgl_i2c_op(b, DGL_I2C_NACK, 0);
        return 0;
    case I2C_FINISH:
        dgl_i2c_op(b, DGL_I2C_STOP, 0);
        b->addr = -1;
        return 0;
    default:
        warn_report_once("dgl-i2c-bridge %s: asynchronous transfers are not supported; "
                         "the address is not acknowledged", b->slot);
        return 1;
    }
}

static int dgl_i2c_send(I2CSlave *i2c, uint8_t data)
{
    return dgl_i2c_op(DGL_I2C_BRIDGE(i2c), DGL_I2C_WRITE, data) ? 1 : 0;
}

static uint8_t dgl_i2c_recv(I2CSlave *i2c)
{
    return dgl_i2c_op(DGL_I2C_BRIDGE(i2c), DGL_I2C_READ, 0);
}

static void dgl_i2c_init(Object *obj)
{
    DGL_I2C_BRIDGE(obj)->addr = -1;
}

static void dgl_i2c_finalize(Object *obj)
{
    g_free(DGL_I2C_BRIDGE(obj)->slot);
}

static void dgl_i2c_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    sc->match_and_add = dgl_i2c_match_and_add;
    sc->event = dgl_i2c_event;
    sc->send = dgl_i2c_send;
    sc->recv = dgl_i2c_recv;
    dc->desc = "EmbedRunner bridge to native I2C targets";
    dc->user_creatable = false;
}

static const TypeInfo dgl_i2c_type_info = {
    .name = TYPE_DGL_I2C_BRIDGE,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(DglI2cBridge),
    .instance_init = dgl_i2c_init,
    .instance_finalize = dgl_i2c_finalize,
    .class_init = dgl_i2c_class_init,
};

static void dgl_i2c_register_types(void)
{
    type_register_static(&dgl_i2c_type_info);
}

type_init(dgl_i2c_register_types)

void dgl_i2c_bridge_attach(DglNodeMachineState *s, Object *parent, I2CBus *bus,
                           const char *slot, uint32_t crossing, DglPadRoute *route)
{
    DeviceState *dev = qdev_new(TYPE_DGL_I2C_BRIDGE);
    DglI2cBridge *b = DGL_I2C_BRIDGE(dev);
    g_autofree char *name = g_strdup_printf("%s-bridge", slot);

    b->s = s;
    b->slot = g_strdup(slot);
    b->crossing = crossing;
    b->route = route;
    if (route) {
        dgl_imx6_attach_bridge(route, dev);
    }
    object_property_add_child(parent, name, OBJECT(dev));
    qdev_realize_and_unref(dev, BUS(bus), &error_fatal);
}
