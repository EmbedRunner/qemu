/*
 * EmbedRunner UART crossings (DGL-65, protocol v5): the chardev backend
 * "dgl-uart" that carries a QEMU UART's line over the link.
 *
 * A UART crossing of the node description (type "uart") names the chardev
 * its device is connected to ("chardev"). Unless the command line already
 * created a chardev with that id (a host endpoint the core routes through
 * QEMU: stdio, a file, null), dgl-node creates a dgl-uart chardev with that
 * id before it builds the devices, so the device connects to it as to any
 * other backend. Everything lives in hw/embedrunner: the chardev type is an
 * ordinary QOM type (no QAPI backend kind, never created from -chardev), and
 * qemu_chardev_new() accepts a NULL backend description.
 *
 * Transmit: the frontend's writes (the guest's TX, vCPU thread, BQL held)
 * become UartTx frames with the virtual time; with sync events they are
 * sync requests, so the core sees every byte at its exact time, before the
 * node reaches its next time-grant boundary (repeatable delivery).
 *
 * Receive: UartRx bytes (in the reply to QuantumDone at a grant boundary, or
 * async) are queued and handed to the frontend as fast as it accepts them
 * (qemu_chr_be_can_write); the rest follows when the frontend asks for more
 * input (chr_accept_input, e.g. the guest read the data register).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "hw/core/cpu.h"
#include "migration/qemu-file-types.h"
#include "dgl-node.h"

#define TYPE_CHARDEV_DGL_UART "chardev-dgl-uart"

/* Most bytes kept for a frontend that does not read (older bytes are dropped). */
#define DGL_UART_RX_LIMIT (64 * 1024)

typedef struct DglUartChardev {
    Chardev parent;
    DglNodeMachineState *s;
    uint32_t crossing;
    GByteArray *rx;           /* received, not yet taken by the frontend */
} DglUartChardev;

DECLARE_INSTANCE_CHECKER(DglUartChardev, DGL_UART_CHARDEV, TYPE_CHARDEV_DGL_UART)

static void dgl_uart_apply(void *opaque, const DglEvent *ev)
{
    dgl_node_apply(opaque, ev);
}

static int dgl_uart_write(Chardev *chr, const uint8_t *buf, int len)
{
    DglUartChardev *u = DGL_UART_CHARDEV(chr);
    DglNodeMachineState *s = u->s;
    uint32_t cpu = current_cpu ? current_cpu->cpu_index : 0;
    int rc;

    if (!s->link || len <= 0) {
        return len;
    }
    rc = dgl_link_uart_tx(s->link, cpu, u->crossing, buf, len,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), dgl_uart_apply, s);
    if (rc != DGL_OK) {
        warn_report_once("dgl-node: UART crossing %u: UartTx failed (%d)",
                         u->crossing, rc);
    }
    /* The line never pushes back: bytes are on their way (or lost with the link). */
    return len;
}

/* Hands queued bytes to the frontend while it takes them. */
static void dgl_uart_flush(DglUartChardev *u)
{
    Chardev *chr = CHARDEV(u);

    while (u->rx->len > 0) {
        int n = qemu_chr_be_can_write(chr);

        if (n <= 0) {
            return;
        }
        n = MIN((guint)n, u->rx->len);
        qemu_chr_be_write(chr, u->rx->data, n);
        g_byte_array_remove_range(u->rx, 0, n);
    }
}

static void dgl_uart_accept_input(Chardev *chr)
{
    dgl_uart_flush(DGL_UART_CHARDEV(chr));
}

static void dgl_uart_init(Object *obj)
{
    DglUartChardev *u = DGL_UART_CHARDEV(obj);

    u->rx = g_byte_array_new();
}

static void dgl_uart_finalize(Object *obj)
{
    DglUartChardev *u = DGL_UART_CHARDEV(obj);

    g_byte_array_unref(u->rx);
}

static void dgl_uart_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_write = dgl_uart_write;
    cc->chr_accept_input = dgl_uart_accept_input;
}

static const TypeInfo dgl_uart_type_info = {
    .name = TYPE_CHARDEV_DGL_UART,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(DglUartChardev),
    .instance_init = dgl_uart_init,
    .instance_finalize = dgl_uart_finalize,
    .class_init = dgl_uart_class_init,
};

static void dgl_uart_register_types(void)
{
    type_register_static(&dgl_uart_type_info);
}

type_init(dgl_uart_register_types)

void dgl_uart_create(DglNodeMachineState *s, const char *id, uint32_t crossing)
{
    Error *err = NULL;
    Chardev *chr;
    DglUartChardev *u;

    chr = qemu_chardev_new(id, TYPE_CHARDEV_DGL_UART, NULL, NULL, &err);
    if (!chr) {
        error_prepend(&err, "dgl-node: UART crossing %u: ", crossing);
        error_report_err(err);
        exit(1);
    }
    u = DGL_UART_CHARDEV(chr);
    u->s = s;
    u->crossing = crossing;
    if (!g_hash_table_insert(s->uarts, GUINT_TO_POINTER(crossing), u)) {
        dgl_desc_fail("crossing %u: duplicate id", crossing);
    }
}

void dgl_uart_reset(DglNodeMachineState *s)
{
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init(&iter, s->uarts);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        DglUartChardev *u = value;
        g_byte_array_set_size(u->rx, 0);
    }
}

void dgl_uart_rx(DglNodeMachineState *s, uint32_t crossing, const uint8_t *data, uint32_t len)
{
    DglUartChardev *u = g_hash_table_lookup(s->uarts, GUINT_TO_POINTER(crossing));

    if (!u) {
        warn_report("dgl-node: UartRx for crossing %u, which is not a bridged UART",
                    crossing);
        return;
    }
    g_byte_array_append(u->rx, data, len);
    if (u->rx->len > DGL_UART_RX_LIMIT) {
        warn_report_once("dgl-node: UART crossing %u: the device does not read; "
                         "dropping old bytes", crossing);
        g_byte_array_remove_range(u->rx, 0, u->rx->len - DGL_UART_RX_LIMIT);
    }
    dgl_uart_flush(u);
}

static gint dgl_uart_cmp(gconstpointer a, gconstpointer b, gpointer unused)
{
    guint x = GPOINTER_TO_UINT(a), y = GPOINTER_TO_UINT(b);

    return x < y ? -1 : x > y;
}

/* Bytes not taken by the device yet, per crossing in id order (DGL-22). */
void dgl_uart_save(DglNodeMachineState *s, QEMUFile *f)
{
    GList *keys = g_list_sort_with_data(g_hash_table_get_keys(s->uarts),
                                        dgl_uart_cmp, NULL);

    qemu_put_be32(f, g_list_length(keys));
    for (GList *l = keys; l; l = l->next) {
        DglUartChardev *u = g_hash_table_lookup(s->uarts, l->data);

        qemu_put_be32(f, GPOINTER_TO_UINT(l->data));
        qemu_put_be32(f, u->rx->len);
        qemu_put_buffer(f, u->rx->data, u->rx->len);
    }
    g_list_free(keys);
}

bool dgl_uart_load(DglNodeMachineState *s, QEMUFile *f, Error **errp)
{
    uint32_t n = qemu_get_be32(f);

    if (n != g_hash_table_size(s->uarts)) {
        error_setg(errp, "dgl-node: the snapshot has %u bridged UARTs, this node %u",
                   n, g_hash_table_size(s->uarts));
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t crossing = qemu_get_be32(f);
        uint32_t len = qemu_get_be32(f);
        DglUartChardev *u = g_hash_table_lookup(s->uarts, GUINT_TO_POINTER(crossing));

        if (!u || len > DGL_UART_RX_LIMIT) {
            error_setg(errp, "dgl-node: bad UART crossing %u (%u bytes) in the snapshot",
                       crossing, len);
            return false;
        }
        g_byte_array_set_size(u->rx, len);
        qemu_get_buffer(f, u->rx->data, len);
    }
    return true;
}
