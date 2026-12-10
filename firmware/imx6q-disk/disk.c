/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "disk.h"

uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }
uint32_t be32(const uint8_t *p) { return __builtin_bswap32(le32(p)); }

uint32_t crc32(const uint8_t *p, uint32_t n)
{
    uint32_t crc = ~0u;
    while (n--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

void copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    while (n--)
        *dst++ = *src++;
}

bool same_bytes(const uint8_t *a, const char *b, uint32_t n)
{
    while (n--)
        if (*a++ != (uint8_t)*b++)
            return false;
    return true;
}

/* Direct DMA only for full sectors. A dedicated bounce sector handles slices. */
bool partition_read(struct span part, uint64_t offset, uint8_t *out, uint32_t n)
{
    uint64_t bytes = (uint64_t)part.size << 9;
    if (offset > bytes || n > bytes - offset)
        return false;
    while (n) {
        uint64_t sector = part.start + (offset >> 9);
        uint32_t within = offset & 511;
        uint32_t take;
        if (!within && n >= 512) {
            uint32_t count = n >> 9;
            if (count > 128)
                count = 128;
            take = count << 9;
            if (!sata_read(sector, count, out))
                return false;
        } else {
            take = n < 512 - within ? n : 512 - within;
            if (!sata_read(sector, 1, SECTOR_BUFFER))
                return false;
            copy_bytes(out, SECTOR_BUFFER + within, take);
        }
        n -= take;
        out += take;
        offset += take;
    }
    return true;
}

static bool extent(struct span p, uint64_t limit)
{
    return p.start && p.size && (uint64_t)p.start + p.size <= limit;
}

static struct span mbr_span(const uint8_t *entry)
{
    return (struct span){le32(entry + 8), le32(entry + 12)};
}

static bool table_signature(const uint8_t *p) { return le16(p + 510) == 0xaa55; }

static bool partitions(uint64_t capacity, struct span *p)
{
    if (!sata_read(0, 1, SECTOR_BUFFER) || !table_signature(SECTOR_BUFFER))
        return false;
    const uint8_t *entry = SECTOR_BUFFER + 446;
    if ((entry[4] != 0x0b && entry[4] != 0x0c) || entry[20] != 0x83 ||
        entry[36] != 0x83 || (entry[52] != 5 && entry[52] != 0x0f))
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = mbr_span(entry + 16 * i);
        if (!extent(p[i], capacity))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (p[i].start < (uint64_t)p[j].start + p[j].size &&
                p[j].start < (uint64_t)p[i].start + p[i].size)
                return false;
    }
    if (!sata_read(p[3].start, 1, SECTOR_BUFFER) || !table_signature(SECTOR_BUFFER) ||
        entry[4] != 0x83)
        return false;
    for (unsigned i = 16; i < 64; ++i)
        if (entry[i])
            return false; /* This profile permits exactly one logical partition. */
    return extent(mbr_span(entry), p[3].size);
}

struct fat { struct span part; uint32_t reserved, sectors, data, clusters, spc; };
static uint8_t fat_sector[512] __attribute__((aligned(4)));
static uint8_t environment[8192] __attribute__((aligned(4)));

static bool fat_next(const struct fat *f, uint32_t *cluster)
{
    if (!partition_read(f->part, ((uint64_t)f->reserved << 9) + 4ull * *cluster,
                        fat_sector, 4))
        return false;
    uint32_t next = le32(fat_sector) & 0x0fffffff;
    if (next >= 0x0ffffff8) {
        *cluster = 0;
        return true;
    }
    if (next < 2 || next - 2 >= f->clusters)
        return false;
    *cluster = next;
    return true;
}

static uint64_t fat_offset(const struct fat *f, uint32_t cluster)
{
    return ((uint64_t)f->data + (uint64_t)(cluster - 2) * f->spc) << 9;
}

static bool fat_env(struct span p)
{
    if (!partition_read(p, 0, fat_sector, 512) || !table_signature(fat_sector))
        return false;
    uint32_t spc = fat_sector[13], reserved = le16(fat_sector + 14);
    uint32_t copies = fat_sector[16], total = le32(fat_sector + 32);
    uint32_t sectors = le32(fat_sector + 36), cluster = le32(fat_sector + 44);
    uint64_t data = reserved + (uint64_t)copies * sectors;
    if (le16(fat_sector + 11) != 512 || !spc || (spc & (spc - 1)) || spc > 128 ||
        !reserved || copies != 2 || le16(fat_sector + 17) || le16(fat_sector + 19) ||
        le16(fat_sector + 22) || le16(fat_sector + 40) || le16(fat_sector + 42) ||
        !sectors || data >= total || total > p.size)
        return false;
    uint32_t clusters = (total - (uint32_t)data) >> __builtin_ctz(spc);
    if (clusters < 65525 || clusters > 0x0fffffed ||
        (clusters + 2ull) * 4 > ((uint64_t)sectors << 9) ||
        cluster < 2 || cluster - 2 >= clusters)
        return false;
    struct fat f = {p, reserved, sectors, (uint32_t)data, clusters, spc};
    uint32_t file = 0;
    /* A boot partition has a tiny root directory. Bound scans even with cycles. */
    for (unsigned i = 0; cluster && i < 32; ++i) {
        bool end = false;
        for (unsigned j = 0; j < spc && !end; ++j) {
            if (!partition_read(p, fat_offset(&f, cluster) + j * 512, fat_sector, 512))
                return false;
            for (unsigned k = 0; k < 512; k += 32) {
                const uint8_t *e = fat_sector + k;
                if (!e[0]) {
                    end = true;
                    break;
                }
                if (e[0] == 0xe5 || (e[11] & 0x18) || !same_bytes(e, "UBOOT   ENV", 11))
                    continue;
                if (file || le32(e + 28) != sizeof environment)
                    return false;
                file = le16(e + 26) | le16(e + 20) << 16;
                if (file < 2 || file - 2 >= clusters)
                    return false;
            }
        }
        if (end)
            cluster = 0;
        else if (!fat_next(&f, &cluster))
            return false;
    }
    if (cluster || !file)
        return false;
    uint32_t offset = 0;
    while (file && offset < sizeof environment) {
        uint32_t take = sizeof environment - offset;
        if (take > spc * 512)
            take = spc * 512;
        if (!partition_read(p, fat_offset(&f, file), environment + offset, take) ||
            !fat_next(&f, &file))
            return false;
        offset += take;
    }
    return !file && offset == sizeof environment;
}

static bool filename_byte(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
}

/* Recognize only the literal load operand of the saved SATA DTB command.
 * Never evaluate commands, arbitrary variable expansion or arbitrary paths. */
static bool dtb_operand(const uint8_t *p, const uint8_t *end, char *name, bool q)
{
    static const char prefix[] = "load ${mender_uboot_root} ${fdtaddr} /boot/";
    bool found = false;
    const uint8_t *first = p;
    for (; p < end; ++p) {
        if ((p != first && p[-1] != ';') ||
            (size_t)(end - p) < sizeof prefix - 1 ||
            !same_bytes(p, prefix, sizeof prefix - 1))
            continue;
        if (found)
            return false;
        p += sizeof prefix - 1;
        unsigned n = 0;
        while (p < end && *p != ';' && *p != ' ') {
            if (n == NAME_MAX - 1)
                return false;
            if (filename_byte(*p)) {
                name[n++] = (char)*p++;
            } else if (q && end - p >= 6 && same_bytes(p, "${cpu}", 6)) {
                name[n++] = 'q';
                p += 6;
            } else {
                return false;
            }
        }
        if (n < 5 || !same_bytes((uint8_t *)name + n - 4, ".dtb", 4))
            return false;
        while (p < end && *p == ' ')
            ++p;
        if (p < end && *p != ';')
            return false;
        name[n] = 0;
        found = true;
        if (p == end)
            break;
    }
    return found;
}

/* Copy literal environment data, never interpret shell commands or expansion.
 * Bound the complete line to 1023 bytes plus its terminating NUL. */
static bool argument(char *out, unsigned *used, const uint8_t *value, size_t n)
{
    if (!n || n >= BOOTARGS_MAX - *used)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (value[i] < 0x20 || value[i] > 0x7e || value[i] == '$' || value[i] == '`')
            return false;
        out[(*used)++] = (char)value[i];
    }
    out[*used] = 0;
    return true;
}

static bool numeric(const uint8_t *value, size_t n)
{
    if (!n || n > 10)
        return false;
    for (size_t i = 0; i < n; ++i)
        if (value[i] < '0' || value[i] > '9')
            return false;
    return true;
}

const char *select_slot(uint64_t capacity, struct boot_selection *boot)
{
    struct span part[4];
    if (!partitions(capacity, part))
        return "partition";
    if (!fat_env(part[0]) || le32(environment) != crc32(environment + 4, sizeof environment - 4))
        return "environment";
    const uint8_t *end = environment + sizeof environment, *p = environment + 4;
    const uint8_t *sata = NULL, *sata_end = NULL;
    const uint8_t *values[3] = {NULL, NULL, NULL};
    size_t lengths[3] = {0, 0, 0};
    static const char *keys[] = {"cmdline_append=", "silopresent=", "sata_retries="};
    static const unsigned key_lengths[] = {15, 12, 13};
    unsigned slot = 0;
    bool cpu = false, upgrade = false;
    while (p < end && *p) {
        const uint8_t *start = p;
        while (p < end && *p)
            ++p;
        if (p == end)
            return "environment";
        size_t n = p - start;
        if (n >= 17 && same_bytes(start, "mender_boot_part=", 17)) {
            if (slot || n != 18 || (start[17] != '2' && start[17] != '3'))
                return "slot";
            slot = start[17] - '0';
        } else if (n >= 18 && same_bytes(start, "upgrade_available=", 18)) {
            if (upgrade || n != 19 || start[18] != '0')
                return "upgrade";
            upgrade = true;
        } else if (n >= 4 && same_bytes(start, "cpu=", 4)) {
            if (cpu || n != 5 || start[4] != 'q')
                return "dtb-selector";
            cpu = true;
        } else if (n >= 9 && same_bytes(start, "sataboot=", 9)) {
            if (sata)
                return "dtb-selector";
            sata = start + 9;
            sata_end = p;
        }
        for (unsigned i = 0; i < 3; ++i) {
            unsigned k = key_lengths[i];
            if (n >= k && same_bytes(start, keys[i], k)) {
                if (values[i])
                    return "bootargs";
                values[i] = start + k;
                lengths[i] = n - k;
            }
        }
        ++p;
    }
    if (p == end || !slot)
        return "slot";
    if (!sata || !dtb_operand(sata, sata_end, boot->dtb, cpu))
        return "dtb-selector";
    if (!values[0] || !values[1] || !values[2] ||
        !numeric(values[1], lengths[1]) || !numeric(values[2], lengths[2]))
        return "bootargs";
    unsigned used = 0;
    const char *root = slot == 2 ? "root=/dev/sda2 rootwait " : "root=/dev/sda3 rootwait ";
    if (!argument(boot->args, &used, (const uint8_t *)root, 24) ||
        !argument(boot->args, &used, values[0], lengths[0]) ||
        !argument(boot->args, &used, (const uint8_t *)" ts-silo=", 9) ||
        !argument(boot->args, &used, values[1], lengths[1]) ||
        !argument(boot->args, &used, (const uint8_t *)" sata_retries=", 14) ||
        !argument(boot->args, &used, values[2], lengths[2]) ||
        !argument(boot->args, &used, (const uint8_t *)" earlycon", 9))
        return "bootargs";
    boot->root = part[slot - 1];
    boot->slot = slot;
    return NULL;
}
