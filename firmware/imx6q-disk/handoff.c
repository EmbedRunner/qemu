/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "disk.h"

#define RAM_START 0x10000000u
#define RAM_BYTES 0x40000000u
/* The ARM boot document names just above the 128 MiB boundary from the start of
 * RAM as a safe DTB location. Like that document, this assumes the decompressed
 * kernel, the zImage's relocated copy and the decompressor's stack and heap end
 * below 128 MiB. The ROM's own state starts at that boundary (layout.h), so the
 * final DTB goes 1 MiB higher, between the stack and the journal scratch.
 * Neither is needed after the handoff. */
#define FINAL_DTB 0x18100000u
#define DTB_SPACE (DTB_MAX + 1024u)
#define INITRD_START (KERNEL_ADDR + 0x02800000u)
_Static_assert(FINAL_DTB >= RAM_START + 0x08000000u, "final DTB below 128 MiB");
_Static_assert(FINAL_DTB >= FIRMWARE_STATE_END, "final DTB overlaps ROM state");
_Static_assert(FINAL_DTB + DTB_SPACE <= JOURNAL_SCRATCH, "final DTB overlaps journal scratch");
_Static_assert(FINAL_DTB + DTB_SPACE <= DTB_ADDR, "final DTB overlaps the DTB load buffer");
_Static_assert(KERNEL_ADDR + KERNEL_MAX <= RAM_START + 0x08000000u,
               "kernel load range reaches the 128 MiB boundary");
#define FDT_BEGIN_NODE 1
#define FDT_END_NODE 2
#define FDT_PROP 3
#define FDT_NOP 4
#define FDT_END 9

struct writer { uint8_t *p, *end; };

static void store_be32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (24 - i * 8));
}

static bool append(struct writer *out, const uint8_t *p, uint32_t n)
{
    if ((size_t)(out->end - out->p) < n)
        return false;
    copy_bytes(out->p, p, n);
    out->p += n;
    return true;
}

static bool word(struct writer *out, uint32_t v)
{
    uint8_t buf[4];
    store_be32(buf, v);
    return append(out, buf, sizeof buf);
}

static bool property(struct writer *out, uint32_t name, const uint8_t *value, uint32_t len)
{
    const uint8_t zeros[4] = {0};
    return word(out, FDT_PROP) && word(out, len) && word(out, name) &&
           append(out, value, len) && append(out, zeros, (0u - len) & 3);
}

static bool equals(const uint8_t *p, uint32_t n, const char *str)
{
    uint32_t i = 0;
    while (i < n && str[i]) {
        if (p[i] != (uint8_t)str[i])
            return false;
        ++i;
    }
    return i == n && !str[i];
}

static bool nul_string(const uint8_t *p, const uint8_t *end, uint32_t *length)
{
    const uint8_t *start = p;
    while (p < end && *p)
        ++p;
    if (p == end)
        return false;
    *length = (uint32_t)(p - start);
    return true;
}

/* Decode the property at `q` (just after its FDT_PROP token) with bounds checks. */
static bool prop_at(const uint8_t *q, const uint8_t *end, const uint8_t *strings,
                    uint32_t strings_len, const uint8_t **name, uint32_t *n,
                    const uint8_t **value, uint32_t *length, const uint8_t **next)
{
    if ((size_t)(end - q) < 8)
        return false;
    uint32_t len = be32(q), name_off = be32(q + 4);
    q += 8;
    if (len > (size_t)(end - q) || ((len + 3) & ~3u) > (size_t)(end - q) ||
        name_off >= strings_len || !nul_string(strings + name_off, strings + strings_len, n))
        return false;
    *name = strings + name_off;
    *value = q;
    *length = len;
    *next = q + ((len + 3) & ~3u);
    return true;
}

/* Whether a NUL-separated string list contains `str`. */
static bool list_has(const uint8_t *value, uint32_t length, const char *str)
{
    uint32_t start = 0;
    for (uint32_t i = 0; i < length; ++i) {
        if (!value[i]) {
            if (equals(value + start, i - start, str))
                return true;
            start = i + 1;
        }
    }
    return false;
}

/* Phandle of the SDMA controller node, or 0. Until SDMA is modeled (DGL-103.12),
 * DMA requests that name it are removed so drivers use their documented
 * non-DMA mode (D-92). */
static uint32_t sdma_phandle(const uint8_t *p, const uint8_t *end, const uint8_t *strings,
                             uint32_t strings_len)
{
    /* Entries are reset when their node begins; no library memset here. */
    bool sdma[33];
    uint32_t phandle[33];
    unsigned depth = 0;
    while ((size_t)(end - p) >= 4) {
        uint32_t token = be32(p);
        p += 4;
        if (token == FDT_BEGIN_NODE) {
            uint32_t n;
            if (depth == 32 || !nul_string(p, end, &n) || (n | 3u) >= (size_t)(end - p))
                return 0;
            p += (n | 3u) + 1;
            ++depth;
            sdma[depth] = false;
            phandle[depth] = 0;
        } else if (token == FDT_PROP) {
            const uint8_t *name, *value;
            uint32_t n, length;
            if (!depth || !prop_at(p, end, strings, strings_len, &name, &n, &value, &length, &p))
                return 0;
            if (equals(name, n, "compatible") && list_has(value, length, "fsl,imx6q-sdma"))
                sdma[depth] = true;
            if ((equals(name, n, "phandle") || equals(name, n, "linux,phandle")) && length == 4)
                phandle[depth] = be32(value);
        } else if (token == FDT_END_NODE) {
            if (!depth)
                return 0;
            if (sdma[depth] && phandle[depth])
                return phandle[depth];
            --depth;
        } else if (token != FDT_NOP) {
            return 0;
        }
    }
    return 0;
}

/* Whether the node whose properties start at `q` requests DMA from `sdma`. */
static bool uses_sdma(const uint8_t *q, const uint8_t *end, const uint8_t *strings,
                      uint32_t strings_len, uint32_t sdma)
{
    while (sdma && (size_t)(end - q) >= 4) {
        uint32_t token = be32(q);
        q += 4;
        if (token == FDT_NOP)
            continue;
        const uint8_t *name, *value;
        uint32_t n, length;
        if (token != FDT_PROP ||
            !prop_at(q, end, strings, strings_len, &name, &n, &value, &length, &q))
            return false;
        if (equals(name, n, "dmas") && length >= 4 && be32(value) == sdma)
            return true;
    }
    return false;
}

static bool node_name(struct writer *out, const char *name, uint32_t bytes)
{
    return word(out, FDT_BEGIN_NODE) && append(out, (const uint8_t *)name, bytes);
}

static bool memory_reg(struct writer *out, uint32_t name, unsigned address, unsigned size)
{
    uint8_t reg[16] = {0};
    if (address < 1 || address > 2 || size < 1 || size > 2)
        return false;
    store_be32(reg + 4 * (address - 1), RAM_START);
    store_be32(reg + 4 * (address + size - 1), RAM_BYTES);
    return property(out, name, reg, (address + size) * 4);
}

/* Rebuild a single checked FDT, keeping its strings and unrelated properties.
 * The emulated RAM and selected root are owned by this boot profile. */
static bool fixup_fdt(const char *cmdline, const struct boot_artifacts *boot)
{
    static const uint8_t names[] = "bootargs\0reg\0device_type";
    const uint8_t *args = (const uint8_t *)cmdline;
    uint32_t args_size = 1;
    while (cmdline[args_size - 1])
        ++args_size;
    const uint8_t *in = (const uint8_t *)DTB_ADDR;
    uint32_t struct_off = be32(in + 8), strings_off = be32(in + 12), rsv_off = be32(in + 16);
    uint32_t struct_len = be32(in + 36), strings_len = be32(in + 32);
    uint32_t bootargs = strings_len, reg = strings_len + 9, type = strings_len + 13;
    uint8_t *dst = (uint8_t *)FINAL_DTB;
    struct writer out = {dst + 40, dst + DTB_SPACE};
    /* Keep the reserve map bytes; append valid tokens at aligned offsets. */
    if (!append(&out, in + rsv_off, struct_off - rsv_off))
        return false;
    uint32_t new_struct = (uint32_t)(out.p - dst);
    const uint8_t *p = in + struct_off, *end = p + struct_len;
    const uint8_t *strings = in + strings_off;
    unsigned depth = 0, address_cells = 2, size_cells = 1;
    bool chosen = false, memory = false, seen_root = false, root_child = false;
    bool address_seen = false, size_seen = false, drop_dma = false;
    uint32_t sdma = sdma_phandle(p, end, strings, strings_len);
    enum { OTHER, CHOSEN, MEMORY } target = OTHER;
#ifdef DGL_LINUX_FIXTURE
    uint32_t initrd_start = 0, initrd_end = 0;
#endif
    while ((size_t)(end - p) >= 4) {
        const uint8_t *start = p;
        uint32_t token = be32(p);
        p += 4;
        if (token == FDT_BEGIN_NODE) {
            uint32_t n;
            if (!nul_string(p, end, &n) || (n | 3u) >= (size_t)(end - p) || depth == 32)
                return false;
            if (!depth) {
                if (seen_root || n)
                    return false;
                seen_root = true;
            } else if (depth == 1) {
                root_child = true;
                target = OTHER;
                if (equals(p, n, "chosen")) {
                    if (chosen)
                        return false;
                    chosen = true;
                    target = CHOSEN;
                } else if (equals(p, n, "memory") ||
                           (n > 7 && same_bytes(p, "memory@", 7))) {
                    if (memory)
                        return false;
                    memory = true;
                    target = MEMORY;
                }
            }
            ++depth;
            p += (n | 3u) + 1;
            drop_dma = uses_sdma(p, end, strings, strings_len, sdma);
            if (!append(&out, start, (uint32_t)(p - start)))
                return false;
            /* Properties must precede children in a node. */
            if (depth == 2 && target == CHOSEN &&
                !property(&out, bootargs, args, args_size))
                return false;
            if (depth == 2 && target == MEMORY &&
                (!property(&out, type, (const uint8_t *)"memory", 7) ||
                 !memory_reg(&out, reg, address_cells, size_cells)))
                return false;
        } else if (token == FDT_PROP) {
            if (!depth || (size_t)(end - p) < 8)
                return false;
            uint32_t length = be32(p), name_off = be32(p + 4), n;
            p += 8;
            if (length > (size_t)(end - p) || length > UINT32_MAX - 3 ||
                ((length + 3) & ~3u) > (size_t)(end - p) ||
                name_off >= strings_len || !nul_string(strings + name_off, strings + strings_len, &n))
                return false;
            const uint8_t *name = strings + name_off, *value = p;
            p += (length + 3) & ~3u;
            if (depth == 1 && equals(name, n, "#address-cells")) {
                if (root_child || address_seen || length != 4)
                    return false;
                address_cells = be32(value);
                address_seen = true;
            } else if (depth == 1 && equals(name, n, "#size-cells")) {
                if (root_child || size_seen || length != 4)
                    return false;
                size_cells = be32(value);
                size_seen = true;
            }
            if (depth == 2 && target == MEMORY &&
                (equals(name, n, "reg") || equals(name, n, "device_type")))
                continue;
            if (drop_dma && (equals(name, n, "dmas") || equals(name, n, "dma-names")))
                continue;
            if (depth == 2 && target == CHOSEN) {
                if (equals(name, n, "bootargs"))
                    continue;
                bool start_prop = equals(name, n, "linux,initrd-start");
                bool end_prop = equals(name, n, "linux,initrd-end");
                if (start_prop || end_prop) {
#ifdef DGL_LINUX_FIXTURE
                    uint32_t *field = start_prop ? &initrd_start : &initrd_end;
                    if (length != 4 || *field || !(*field = be32(value)))
                        return false;
#else
                    return false; /* The supplied disk profile has no initrd. */
#endif
                }
            }
            if (!append(&out, start, (uint32_t)(p - start)))
                return false;
        } else if (token == FDT_END_NODE) {
            if (!depth)
                return false;
            drop_dma = false; /* properties precede child nodes */
            if (--depth == 1)
                target = OTHER;
            if (!depth) {
                if (!chosen && (!node_name(&out, "chosen\0", 8) ||
                                !property(&out, bootargs, args, args_size) ||
                                !word(&out, FDT_END_NODE)))
                    return false;
                if (!memory && (!node_name(&out, "memory@10000000\0\0\0\0", 16) ||
                                !property(&out, type, (const uint8_t *)"memory", 7) ||
                                !memory_reg(&out, reg, address_cells, size_cells) ||
                                !word(&out, FDT_END_NODE)))
                    return false;
            }
            if (!word(&out, token))
                return false;
        } else if (token == FDT_NOP) {
            continue;
        } else if (token == FDT_END) {
            if (depth || !seen_root || p != end || !word(&out, token))
                return false;
#ifdef DGL_LINUX_FIXTURE
            if (initrd_start != INITRD_START || initrd_end <= initrd_start ||
                initrd_end > KERNEL_ADDR + boot->kernel_size)
                return false;
#else
            (void)boot;
#endif
            uint32_t new_strings = (uint32_t)(out.p - dst);
            if (!append(&out, strings, strings_len) || !append(&out, names, sizeof names))
                return false;
            copy_bytes(dst, in, 40);
            store_be32(dst + 4, (uint32_t)(out.p - dst));
            store_be32(dst + 8, new_struct);
            store_be32(dst + 12, new_strings);
            store_be32(dst + 16, 40);
            store_be32(dst + 32, strings_len + sizeof names);
            store_be32(dst + 36, new_strings - new_struct);
            return true;
        } else {
            return false;
        }
    }
    return false;
}

const char *prepare_handoff(const char *args, const struct boot_artifacts *boot)
{
    const uint8_t *kernel = (const uint8_t *)KERNEL_ADDR;
    if (boot->kernel_size < 48 || le32(kernel + 36) != 0x016f2818)
        return "zimage";
    uint32_t start = le32(kernel + 40), end = le32(kernel + 44);
    if (start != 0 || end < 48 || end > boot->kernel_size)
        return "zimage";
#ifdef DGL_LINUX_FIXTURE
    if (end > INITRD_START - KERNEL_ADDR)
        return "zimage";
#endif
    return fixup_fdt(args, boot) ? NULL : "dtb-fixup";
}

extern void enter_linux(uint32_t entry, uint32_t dtb) __attribute__((noreturn));

void handoff(const struct boot_artifacts *boot)
{
    enter_linux(boot->entry, FINAL_DTB);
}
