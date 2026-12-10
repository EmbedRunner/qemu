/* Opt-in register stubs for boot diagnostics.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "migration/blocker.h"
#include "qemu/error-report.h"
#include "qobject/qjson.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "dgl-node.h"

typedef struct {
    uint32_t initial;
    uint32_t value;
    bool present;
    bool configured;
} DiagnosticWord;

typedef struct {
    MemoryRegion region;
    uint64_t base;
    unsigned words;
    DiagnosticWord *reg;
    bool latch;
    bool trace;
    unsigned traces;
} DiagnosticMmio;

static void diagnostic_reset(void *opaque)
{
    DiagnosticMmio *mmio = opaque;

    for (unsigned i = 0; i < mmio->words; i++) {
        mmio->reg[i].value = mmio->reg[i].initial;
    }
}

static void diagnostic_trace(DiagnosticMmio *mmio, hwaddr offset, char op,
                             uint64_t value, bool present)
{
    if (mmio->trace && mmio->traces < 256) {
        mmio->traces++;
        info_report("dgl-diagnostic-mmio: %c 0x%08" PRIx64 " = 0x%08"
                    PRIx64 " %s", op, (uint64_t)(mmio->base + offset), value,
                    present ? "ok" : "unmapped");
        if (mmio->traces == 256) {
            info_report("dgl-diagnostic-mmio: trace limit reached for 0x%08"
                        PRIx64, mmio->base);
        }
    }
}

static MemTxResult diagnostic_read(void *opaque, hwaddr offset, uint64_t *value,
                                   unsigned size, MemTxAttrs attrs)
{
    DiagnosticMmio *mmio = opaque;
    DiagnosticWord *word = &mmio->reg[offset / 4];

    *value = word->value;
    diagnostic_trace(mmio, offset, 'R', *value, word->present);
    return word->present ? MEMTX_OK : MEMTX_DECODE_ERROR;
}

static MemTxResult diagnostic_write(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size, MemTxAttrs attrs)
{
    DiagnosticMmio *mmio = opaque;
    DiagnosticWord *word = &mmio->reg[offset / 4];

    diagnostic_trace(mmio, offset, 'W', value, word->present);
    if (!word->present) {
        return MEMTX_DECODE_ERROR;
    }
    if (mmio->latch) {
        word->value = value;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps diagnostic_ops = {
    .read_with_attrs = diagnostic_read,
    .write_with_attrs = diagnostic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void diagnostic_map(MachineState *machine, QDict *config)
{
    const char *what = "diagnostic MMIO window";
    uint64_t base = dgl_desc_u64(config, "base", what);
    uint64_t size = dgl_desc_u64(config, "size", what);
    const char *writes = dgl_desc_opt_str(config, "writes", what);
    MemoryRegion *system = get_system_memory();
    MemoryRegionSection existing;
    DiagnosticMmio *mmio;
    const QListEntry *entry;

    if (!size || size > 0x10000 || ((size | base) & 3) ||
        base > (UINT64_C(1) << 32) - size) {
        dgl_desc_fail("%s: expected an aligned 32-bit range up to 64 KiB", what);
    }
    if (writes && strcmp(writes, "ignore") && strcmp(writes, "latch")) {
        dgl_desc_fail("%s: writes must be ignore or latch", what);
    }
    existing = memory_region_find(system, base, size);
    if (existing.mr) {
        memory_region_unref(existing.mr);
        dgl_desc_fail("%s: 0x%08" PRIx64 " overlaps an existing mapping", what, base);
    }

    mmio = g_new0(DiagnosticMmio, 1);
    mmio->base = base;
    mmio->words = size / 4;
    mmio->reg = g_new0(DiagnosticWord, mmio->words);
    mmio->latch = writes && !strcmp(writes, "latch");
    mmio->trace = qdict_haskey(config, "trace") &&
                  dgl_desc_bool(config, "trace", what);
    if (qdict_haskey(config, "default")) {
        uint32_t value = dgl_desc_u32(config, "default", what);
        for (unsigned i = 0; i < mmio->words; i++) {
            mmio->reg[i].present = true;
            mmio->reg[i].initial = value;
        }
    }
    if (qdict_haskey(config, "registers")) {
        QList *regs = dgl_desc_list(config, "registers", what);

        QLIST_FOREACH_ENTRY(regs, entry) {
            QDict *reg = dgl_desc_entry(entry, "diagnostic register");
            uint64_t offset = dgl_desc_u64(reg, "offset", "diagnostic register");
            DiagnosticWord *word;

            if (offset >= size || (offset & 3)) {
                dgl_desc_fail("%s: invalid register offset 0x%" PRIx64, what, offset);
            }
            word = &mmio->reg[offset / 4];
            if (word->configured) {
                dgl_desc_fail("%s: duplicate register offset 0x%" PRIx64, what, offset);
            }
            word->configured = word->present = true;
            word->initial = dgl_desc_u32(reg, "value", "diagnostic register");
        }
    }

    diagnostic_reset(mmio);
    memory_region_init_io(&mmio->region, OBJECT(machine), &diagnostic_ops,
                          mmio, "dgl.diagnostic-mmio", size);
    memory_region_add_subregion(system, base, &mmio->region);
    qemu_register_reset(diagnostic_reset, mmio);
}

void dgl_diagnostic_mmio_init(MachineState *machine)
{
    static Error *migration_blocker;
    const char *path = getenv("DGL_DIAGNOSTIC_MMIO");
    g_autofree char *text = NULL;
    QObject *root;
    GError *file_error = NULL;
    Error *json_error = NULL;
    QList *windows;
    const QListEntry *entry;
    gsize len;

    if (!path) {
        return;
    }
    if (!g_file_get_contents(path, &text, &len, &file_error)) {
        dgl_desc_fail("cannot read diagnostic MMIO file %s: %s", path,
                      file_error->message);
    }
    if (len > 65536 || memchr(text, 0, len)) {
        dgl_desc_fail("diagnostic MMIO file must be JSON text up to 64 KiB");
    }
    root = qobject_from_json(text, &json_error);
    if (!root) {
        dgl_desc_fail("invalid diagnostic MMIO JSON: %s",
                      error_get_pretty(json_error));
    }
    windows = qobject_to(QList, root);
    if (!windows || qlist_size(windows) > 16) {
        dgl_desc_fail("diagnostic MMIO file must contain an array of at most 16 windows");
    }
    if (!qlist_empty(windows)) {
        error_setg(&migration_blocker, "diagnostic MMIO does not support migration");
        migrate_add_blocker(&migration_blocker, &error_fatal);
    }
    QLIST_FOREACH_ENTRY(windows, entry) {
        diagnostic_map(machine, dgl_desc_entry(entry, "diagnostic MMIO window"));
    }
    /* Boot evidence relies on this line to show whether overlays were active. */
    if (!qlist_empty(windows)) {
        warn_report("dgl-diagnostic-mmio: %zu window(s) active from %s",
                    qlist_size(windows), path);
    }
    qobject_unref(root);
}
