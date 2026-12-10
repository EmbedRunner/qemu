/* Bounded digital GPIO consumers. SPDX-License-Identifier: GPL-2.0-or-later
 * Fixed-regulator DT binding: absent enable-active-high means active low.
 * No analog power timing, CAN ACK/error accounting or controller reset is added.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "dgl-imx6-gpio-board.h"

#define TYPE_DGL_GPIO_BOARD "dgl-imx6-gpio-board"
OBJECT_DECLARE_SIMPLE_TYPE(DglGpioBoard, DGL_GPIO_BOARD)

typedef struct GatePort {
    CanBusClientState client;
    DglGpioBoard *board;
    unsigned side;
} GatePort;

struct DglGpioBoard {
    DeviceState parent_obj;
    FslIMX6State *soc;
    GatePort port[2];
};

static const struct {
    const char *name;
    unsigned bank, pin;
    bool active_low;
} pins[] = {
    { "led-blue", 3, 25, false },
    { "led-green", 2, 27, true },
    { "led-red", 0, 2, true },
    { "led-yellow", 0, 9, true },
    { "can2-supply", 5, 31, true },
};

static bool powered(DglGpioBoard *s)
{
    IMXGPIOState *gpio = &s->soc->gpio[5];

    /* An input/floating pin is deliberately treated as supply off. */
    return (gpio->gdir & BIT(31)) && !(gpio->dr & BIT(31));
}

static void observe_pin(void *opaque, int n, int unused)
{
    DglGpioBoard *s = opaque;
    IMXGPIOState *gpio = &s->soc->gpio[pins[n].bank];
    bool driven = (gpio->gdir >> pins[n].pin) & 1;
    bool level = (gpio->dr >> pins[n].pin) & 1;

    fprintf(stderr, "DGL_GPIO ns=%" PRId64 " pin=%s bank=%u offset=%u"
            " driven=%u level=%u active=%u\n",
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), pins[n].name,
            pins[n].bank + 1, pins[n].pin, driven, level,
            driven && (level != pins[n].active_low));
}

static bool gate_can_receive(CanBusClientState *client)
{
    /* Receive even while off so the discarded stimulus is observable. */
    return true;
}

static ssize_t gate_receive(CanBusClientState *client,
                            const qemu_can_frame *frames, size_t count)
{
    GatePort *port = container_of(client, GatePort, client);
    DglGpioBoard *s = port->board;
    bool on = powered(s);
    ssize_t delivered = 0;

    for (size_t i = 0; i < count; i++) {
        const qemu_can_frame *f = &frames[i];
        bool classic = !f->flags && f->can_dlc <= 8 &&
                       !(f->can_id & QEMU_CAN_ERR_FLAG);
        fprintf(stderr, "DGL_CAN ns=%" PRId64 " channel=2 direction=%s"
                " powered=%u event=%s id=%08x dlc=%u data=",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                port->side ? "rx" : "tx", on,
                !classic ? "unsupported" : on ? "forward" : "power-drop",
                f->can_id, f->can_dlc);
        for (unsigned j = 0; j < MIN(f->can_dlc, 8); j++) {
            fprintf(stderr, "%02x", f->data[j]);
        }
        fputc('\n', stderr);
        if (on && classic) {
            /* No queue: power-off frames cannot reappear when power returns. */
            delivered |= can_bus_client_send(&s->port[1 - port->side].client, f, 1) > 0;
        }
    }
    return delivered;
}

static CanBusClientInfo gate_info = {
    .can_receive = gate_can_receive,
    .receive = gate_receive,
};

static bool get_powered(Object *obj, Error **errp)
{
    return powered(DGL_GPIO_BOARD(obj));
}

CanBusState *dgl_imx6_can_bus(Object *owner, const char *name)
{
    Object *bus = object_new(TYPE_CAN_BUS);

    object_property_add_child(owner, name, bus);
    object_unref(bus);
    return CAN_BUS(bus);
}

void dgl_imx6_gpio_board(Object *owner, FslIMX6State *soc)
{
    DeviceState *dev = qdev_new(TYPE_DGL_GPIO_BOARD);
    DglGpioBoard *s = DGL_GPIO_BOARD(dev);
    CanBusState *external = dgl_imx6_can_bus(owner, "can2-external");

    s->soc = soc;
    object_property_add_child(owner, "gpio-board", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    object_property_add_bool(OBJECT(dev), "can2-powered", get_powered, NULL);
    for (unsigned i = 0; i < 2; i++) {
        s->port[i].board = s;
        s->port[i].side = i;
        s->port[i].client.info = &gate_info;
        can_bus_insert_client(i ? external : soc->canbus[1], &s->port[i].client);
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(pins); i++) {
        /* Notification on this pin's DR/GDIR changes, reset and restoration. */
        qdev_connect_gpio_out_named(DEVICE(&soc->gpio[pins[i].bank]),
            "output-enable", pins[i].pin, qemu_allocate_irq(observe_pin, s, i));
    }
}

static void board_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->user_creatable = false;
    dc->desc = "i.MX6Q bounded GPIO consumers and CAN2 supply gate";
    /* No mutable state: power and observations derive from migrated GPIOs. */
}

static const TypeInfo board_type = {
    .name = TYPE_DGL_GPIO_BOARD,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(DglGpioBoard),
    .class_init = board_class_init,
};
static void register_types(void)
{
    type_register_static(&board_type);
}
type_init(register_types)
