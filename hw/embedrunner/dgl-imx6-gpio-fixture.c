/* Isolated CAN/GPIO verification fixture. SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "migration/vmstate.h"
#include "dgl-imx6-gpio-board.h"

#define TYPE_CAN_FIXTURE "dgl-can-fixture-peer"
OBJECT_DECLARE_SIMPLE_TYPE(CanFixture, CAN_FIXTURE)
struct CanFixture {
    DeviceState parent_obj;
    CanBusClientState client;
    uint64_t received;
    uint32_t last_id;
    uint8_t last_dlc, last_data[8];
};

static bool can_receive(CanBusClientState *client) { return true; }
static ssize_t receive(CanBusClientState *client, const qemu_can_frame *f, size_t n)
{
    CanFixture *s = container_of(client, CanFixture, client);
    for (size_t i = 0; i < n; i++) {
        if (f[i].can_dlc > 8 || f[i].flags) { continue; }
        s->received++;
        s->last_id = f[i].can_id;
        s->last_dlc = f[i].can_dlc;
        memcpy(s->last_data, f[i].data, 8);
        if ((f[i].can_id & ~QEMU_CAN_EFF_FLAG) == 0x5a0) {
            qemu_can_frame reply = f[i];
            reply.can_id = (f[i].can_id & QEMU_CAN_EFF_FLAG) | 0x5a1;
            can_bus_client_send(client, &reply, 1);
        }
    }
    return n;
}
static CanBusClientInfo peer_info = { .can_receive = can_receive, .receive = receive };

static void inject(Object *obj, const char *value, Error **errp)
{
    CanFixture *s = CAN_FIXTURE(obj);
    qemu_can_frame frame = { 0 };
    size_t len = strlen(value);
    if (len < 9 || len > 25 || value[8] != '#' || (len - 9) % 2) {
        error_setg(errp, "expected eight hex CAN-ID digits, #, and 0..8 hex bytes");
        return;
    }
    for (size_t i = 0; i < len; i++) {
        if (i != 8 && !g_ascii_isxdigit(value[i])) {
            error_setg(errp, "invalid hex frame");
            return;
        }
    }
    frame.can_id = strtoul(value, NULL, 16);
    if (frame.can_id & QEMU_CAN_ERR_FLAG ||
        (!(frame.can_id & QEMU_CAN_EFF_FLAG) &&
         (frame.can_id & QEMU_CAN_EFF_MASK) > QEMU_CAN_SFF_MASK)) {
        error_setg(errp, "expected a valid classical CAN data/RTR identifier");
        return;
    }
    frame.can_dlc = (len - 9) / 2;
    for (unsigned i = 0; i < frame.can_dlc; i++) {
        frame.data[i] = (g_ascii_xdigit_value(value[9 + 2 * i]) << 4) |
                        g_ascii_xdigit_value(value[10 + 2 * i]);
    }
    can_bus_client_send(&s->client, &frame, 1);
}
static char *last(Object *obj, Error **errp)
{
    CanFixture *s = CAN_FIXTURE(obj);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "%08x#", s->last_id);
    for (unsigned i = 0; i < s->last_dlc; i++) {
        g_string_append_printf(out, "%02x", s->last_data[i]);
    }
    return g_string_free(out, false);
}
static int peer_post_load(void *opaque, int version_id)
{
    return CAN_FIXTURE(opaque)->last_dlc <= 8 ? 0 : -EINVAL;
}
static const VMStateDescription peer_vmstate = {
    .name = TYPE_CAN_FIXTURE, .version_id = 1, .minimum_version_id = 1,
    .post_load = peer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(received, CanFixture),
        VMSTATE_UINT32(last_id, CanFixture),
        VMSTATE_UINT8(last_dlc, CanFixture),
        VMSTATE_UINT8_ARRAY(last_data, CanFixture, 8),
        VMSTATE_END_OF_LIST(),
    },
};
static void peer_class(ObjectClass *klass, const void *data)
{
    DEVICE_CLASS(klass)->vmsd = &peer_vmstate;
    DEVICE_CLASS(klass)->user_creatable = false;
}

static void fixture_init(MachineState *machine)
{
    Object *owner = OBJECT(machine);
    MachineClass *parent = MACHINE_CLASS(object_class_get_parent(object_get_class(owner)));
    CanBusState *bus0 = dgl_imx6_can_bus(owner, "can1-internal");
    object_property_set_link(owner, "canbus0", OBJECT(bus0), &error_fatal);
    CanBusState *bus = dgl_imx6_can_bus(owner, "can2-internal");
    object_property_set_link(owner, "canbus1", OBJECT(bus), &error_fatal);
    parent->init(machine);
    FslIMX6State *soc = FSL_IMX6(object_resolve_path_component(owner, "soc"));
    dgl_imx6_gpio_board(owner, soc);
    for (unsigned i = 0; i < 2; i++) {
    CanFixture *s = CAN_FIXTURE(qdev_new(TYPE_CAN_FIXTURE));
    object_property_add_child(owner, i ? "can-peer" : "can1-peer", OBJECT(s));
    qdev_realize_and_unref(DEVICE(s), NULL, &error_fatal);
    object_property_add_uint64_ptr(OBJECT(s), "received", &s->received, OBJ_PROP_FLAG_READ);
    object_property_add_str(OBJECT(s), "inject", NULL, inject);
    object_property_add_str(OBJECT(s), "last", last, NULL);
    s->client.info = &peer_info;
    can_bus_insert_client(i ? CAN_BUS(object_resolve_path_component(owner, "can2-external")) : bus0,
                          &s->client);
    }
}
static void fixture_class(ObjectClass *klass, const void *data)
{
    MACHINE_CLASS(klass)->desc = "i.MX6Q GPIO and isolated CAN2 verification fixture";
    MACHINE_CLASS(klass)->init = fixture_init;
}
static const TypeInfo types[] = {
    { .name = TYPE_CAN_FIXTURE, .parent = TYPE_DEVICE,
      .instance_size = sizeof(CanFixture), .class_init = peer_class },
    { .name = MACHINE_TYPE_NAME("dgl-imx6-gpio-test"),
      .parent = MACHINE_TYPE_NAME("sabrelite"), .class_init = fixture_class },
};
DEFINE_TYPES(types)
