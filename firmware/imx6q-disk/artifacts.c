/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "disk.h"

#define MODE_TYPE 0xf000
#define MODE_DIR  0x4000
#define MODE_FILE 0x8000
#define MODE_LINK 0xa000

struct ext {
    struct span part;
    uint32_t blocks, inodes, first, shift, blocks_per_group, inodes_per_group, inode_size;
    bool dir_filetype;
};
struct inode { uint8_t raw[128]; };
static uint8_t block[4096] __attribute__((aligned(4)));
static uint8_t journal_block[4096] __attribute__((aligned(4)));

/* Bounded scratch DDR, outside the ROM stack, kernel and DTB load ranges.
 * The disk is never written: Linux subsequently performs durable recovery. */
#define JOURNAL_ENTRIES 16384u
struct journal_entry { uint32_t target, source, flags, transaction; };
#define JOURNAL_VIEW ((struct journal_entry *)JOURNAL_SCRATCH)
#define JOURNAL_PENDING ((struct journal_entry *)(JOURNAL_SCRATCH + 0x100000u))
_Static_assert(JOURNAL_ENTRIES * sizeof(struct journal_entry) <= 0x100000u,
               "journal tables exceed their scratch halves");
static uint32_t journal_count;
static bool recover_journal(const struct ext *fs, uint32_t number, const uint8_t *uuid);

static bool ext_read(const struct ext *fs, uint64_t offset, uint8_t *out, uint32_t n)
{
    uint32_t bs = 1u << fs->shift;
    while (n) {
        uint32_t target = offset >> fs->shift, within = offset & (bs - 1);
        uint32_t take = bs - within, source = target, flags = 0;
        if (take > n) take = n;
        if (target >= fs->blocks) return false;
        for (uint32_t i = journal_count; i; --i) {
            struct journal_entry e = JOURNAL_VIEW[i - 1];
            if (e.target != target) continue;
            /* A revoke suppresses older committed copies, including copies
             * from the same transaction; later transactions may reuse it. */
            source = e.source ? e.source : target;
            flags = e.flags;
            break;
        }
        if (!partition_read(fs->part, ((uint64_t)source << fs->shift) + within, out, take))
            return false;
        if (flags & 1) {
            static const uint8_t magic[] = {0xc0, 0x3b, 0x39, 0x98};
            for (uint32_t i = 0; i < take && within + i < 4; ++i)
                out[i] = magic[within + i];
        }
        offset += take; out += take; n -= take;
    }
    return true;
}

/* Cortex-A9 has no integer divide instruction. Bound the division to 32 shifts. */
static uint32_t quotient(uint32_t n, uint32_t d, uint32_t *remainder)
{
    uint32_t q = 0;
    for (int i = 31; i >= 0; --i) {
        if ((n >> i) >= d) {
            n -= d << i;
            q |= 1u << i;
        }
    }
    *remainder = n;
    return q;
}

static bool ext_open(struct span part, struct ext *fs)
{
    journal_count = 0;
    if (!partition_read(part, 1024, block, 1024) || le16(block + 56) != 0xef53 ||
        (le16(block + 58) & ~1u))
        return false;
    uint32_t log = le32(block + 24), rev = le32(block + 76);
    uint32_t incompat = le32(block + 96), ro = le32(block + 100);
    if (log > 2 || rev > 1 || (incompat & ~6u) || (ro & ~7u))
        return false;
    uint32_t first = le32(block + 20), shift = 10 + log;
    uint32_t blocks = le32(block + 4), inodes = le32(block);
    uint32_t bpg = le32(block + 32), ipg = le32(block + 40);
    uint32_t size = rev ? le16(block + 88) : 128;
    if (first != !log || blocks <= first + 1 || inodes < 2 ||
        ((uint64_t)blocks << shift) > ((uint64_t)part.size << 9) ||
        !bpg || bpg > (8u << shift) || !ipg || ipg > (8u << shift) ||
        size < 128 || size > (1u << shift) || (size & (size - 1)))
        return false;
    uint32_t rem, groups = 1 + quotient(blocks - first - 1, bpg, &rem);
    if ((uint64_t)groups * ipg < inodes ||
        ((uint64_t)(first + 1) << shift) + (uint64_t)groups * 32 > ((uint64_t)blocks << shift))
        return false;
    *fs = (struct ext){part, blocks, inodes, first, shift, bpg, ipg, size, incompat & 2};
    if ((incompat & 4) || le16(block + 58) != 1) {
        uint8_t uuid[16];
        copy_bytes(uuid, block + 104, 16);
        if (!(le32(block + 92) & 4) || le32(block + 228) ||
            !recover_journal(fs, le32(block + 224), uuid))
            return false;
    }
    return true;
}

static bool read_inode(const struct ext *fs, uint32_t number, struct inode *ino)
{
    if (!number || number > fs->inodes)
        return false;
    uint32_t index, group = quotient(number - 1, fs->inodes_per_group, &index);
    uint64_t descriptor = ((uint64_t)(fs->first + 1) << fs->shift) + (uint64_t)group * 32;
    uint8_t table[4];
    if (!ext_read(fs, descriptor + 8, table, 4))
        return false;
    uint32_t start = le32(table);
    uint64_t group_start = (uint64_t)group * fs->blocks_per_group + fs->first;
    uint64_t group_end = group_start + fs->blocks_per_group;
    if (group_end > fs->blocks)
        group_end = fs->blocks;
    if (start <= group_start || start >= group_end ||
        (uint64_t)fs->inodes_per_group * fs->inode_size > (group_end - start) << fs->shift)
        return false;
    return ext_read(fs, ((uint64_t)start << fs->shift) + (uint64_t)index * fs->inode_size,
                          ino->raw, sizeof ino->raw) && !(le32(ino->raw + 32) & 0x80000);
}

static uint32_t mode(const struct inode *ino) { return le16(ino->raw) & MODE_TYPE; }
static uint32_t size_of(const struct inode *ino) { return le32(ino->raw + 4); }

static bool file_block(const struct ext *fs, const struct inode *ino,
                       uint32_t index, uint32_t *physical)
{
    if (index < 12) {
        *physical = le32(ino->raw + 40 + index * 4);
    } else {
        index -= 12;
        unsigned bits = fs->shift - 2;
        uint32_t mask = (1u << bits) - 1;
        unsigned levels = 1;
        while (levels < 3 && index >= 1u << (bits * levels))
            index -= 1u << (bits * levels++);
        if (index >= 1u << (bits * levels))
            return false;
        *physical = le32(ino->raw + 40 + (11 + levels) * 4);
        while (levels && *physical) {
            if (*physical >= fs->blocks)
                return false;
            uint32_t entry = (index >> (bits * --levels)) & mask;
            uint8_t ptr[4];
            if (!ext_read(fs, ((uint64_t)*physical << fs->shift) + entry * 4, ptr, 4))
                return false;
            *physical = le32(ptr);
        }
    }
    return *physical && *physical < fs->blocks;
}

/* On-disk format: Linux ext4 documentation, Journal (jbd2), sections 3.6.3-8.
 * Support classic 32-bit tags/revokes only. Checksummed, external, 64-bit and
 * fast-commit journals fail closed rather than being interpreted incorrectly. */
static bool recover_journal(const struct ext *fs, uint32_t number, const uint8_t *uuid)
{
    struct inode journal;
    uint32_t physical, bs = 1u << fs->shift;
    if (!read_inode(fs, number, &journal) || mode(&journal) != MODE_FILE ||
        !file_block(fs, &journal, 0, &physical) ||
        !partition_read(fs->part, (uint64_t)physical << fs->shift, journal_block, bs))
        return false;
    const uint8_t *s = journal_block;
    uint32_t length = be32(s + 16), first = be32(s + 20), sequence = be32(s + 24);
    uint32_t position = be32(s + 28);
    if (be32(s) != 0xc03b3998 || be32(s + 4) != 4 || be32(s + 12) != bs ||
        length < 2 || length > 65536 || !first || first >= length ||
        (uint64_t)length * bs != size_of(&journal) || be32(s + 32) ||
        be32(s + 36) || (be32(s + 40) & ~1u) || be32(s + 44) || be32(s + 64) != 1 ||
        !same_bytes(s + 48, (const char *)uuid, 16))
        return false;
    if (!position) return true;
    if (position < first || position >= length) return false;
    uint32_t consumed = 0, pending = 0, transaction = 0;
    while (consumed < length - first) {
        uint32_t saved = journal_count; journal_count = 0;
        bool mapped = file_block(fs, &journal, position, &physical);
        journal_count = saved;
        if (!mapped ||
            !partition_read(fs->part, (uint64_t)physical << fs->shift, journal_block, bs))
            return false;
        if (++position == length) position = first;
        ++consumed;
        if (be32(s) != 0xc03b3998 || be32(s + 8) != sequence)
            return true; /* incomplete tail is not a committed transaction */
        uint32_t type = be32(s + 4);
        if (type == 1) {
            bool last = false;
            for (uint32_t off = 12; !last;) {
                if (off + 8 > bs || pending == JOURNAL_ENTRIES || consumed >= length - first)
                    return false;
                uint32_t target = be32(s + off), flags = be32(s + off + 4);
                off += 8;
                if (target >= fs->blocks || (flags & ~15u) || (flags & 4))
                    return false;
                if (!(flags & 2)) {
                    /* Classic internal journals may leave tag UUIDs zero. The
                     * journal superblock identifies this filesystem. */
                    if (off + 16 > bs) return false;
                    off += 16;
                }
                /* Journal storage is preallocated: resolve it against the
                 * original inode, never against the recovered metadata view. */
                uint32_t saved = journal_count; journal_count = 0;
                bool ok = file_block(fs, &journal, position, &physical);
                journal_count = saved;
                if (!ok) return false;
                JOURNAL_PENDING[pending++] = (struct journal_entry){target, physical, flags & 1, transaction};
                if (++position == length) position = first;
                ++consumed;
                last = flags & 8;
            }
        } else if (type == 5) {
            uint32_t count = be32(s + 12);
            if (count < 16 || count > bs || (count & 3)) return false;
            for (uint32_t off = 16; off < count; off += 4) {
                uint32_t target = be32(s + off);
                if (target >= fs->blocks || pending == JOURNAL_ENTRIES) return false;
                JOURNAL_PENDING[pending++] = (struct journal_entry){target, 0, 0, transaction};
            }
        } else if (type == 2) {
            if (pending > JOURNAL_ENTRIES - journal_count) return false;
            /* Put revokes after updates, so they win within a transaction. */
            for (unsigned revoke = 0; revoke < 2; ++revoke)
                for (uint32_t i = 0; i < pending; ++i)
                    if ((!JOURNAL_PENDING[i].source) == revoke)
                        JOURNAL_VIEW[journal_count++] = JOURNAL_PENDING[i];
            pending = 0; ++sequence; ++transaction;
        } else {
            return false;
        }
    }
    return false; /* a full ring without an end marker is not a valid log */
}

static bool read_file(const struct ext *fs, const struct inode *ino, uint32_t offset,
                      uint8_t *dst, uint32_t n)
{
    if (offset > size_of(ino) || n > size_of(ino) - offset)
        return false;
    uint32_t block_size = 1u << fs->shift;
    while (n) {
        uint32_t physical, within = offset & (block_size - 1);
        uint32_t take = block_size - within;
        if (take > n)
            take = n;
        if (!file_block(fs, ino, offset >> fs->shift, &physical) ||
            !ext_read(fs, ((uint64_t)physical << fs->shift) + within, dst, take))
            return false;
        dst += take;
        offset += take;
        n -= take;
    }
    return true;
}

static bool lookup(const struct ext *fs, const struct inode *dir,
                   const char *name, struct inode *result)
{
    uint32_t block_size = 1u << fs->shift, size = size_of(dir);
    if (mode(dir) != MODE_DIR || !size || (size & (block_size - 1)) || size > 256 * 1024)
        return false;
    uint32_t len = 0, match = 0;
    while (name[len])
        ++len;
    for (uint32_t i = 0; i < size; i += block_size) {
        if (!read_file(fs, dir, i, block, block_size))
            return false;
        for (uint32_t j = 0; j < block_size;) {
            const uint8_t *p = block + j;
            if (block_size - j < 8)
                return false;
            uint32_t number = le32(p), record = le16(p + 4);
            uint32_t bytes = fs->dir_filetype ? p[6] : le16(p + 6);
            if (record < 8 || (record & 3) || record > block_size - j || bytes > record - 8)
                return false;
            if (number && bytes == len && same_bytes(p + 8, name, len)) {
                if (match)
                    return false;
                match = number;
            }
            j += record;
        }
    }
    return match && read_inode(fs, match, result);
}

static bool boot_file(const struct ext *fs, const struct inode *dir, const char *name,
                      struct inode *file)
{
    /* Boot aliases in this profile are same-directory inline symlinks. */
    char target[61];
    for (unsigned links = 0; links <= 4; ++links) {
        if (!lookup(fs, dir, name, file))
            return false;
        if (mode(file) == MODE_FILE)
            return le32(file->raw + 108) == 0;
        uint32_t n = size_of(file);
        if (mode(file) != MODE_LINK || !n || n > 60 || le32(file->raw + 28))
            return false;
        for (uint32_t i = 0; i < n; ++i) {
            uint8_t c = file->raw[40 + i];
            if (!c || c == '/')
                return false;
            target[i] = (char)c;
        }
        target[n] = 0;
        name = target;
    }
    return false;
}

static bool dtb_valid(const uint8_t *p, uint32_t file_size, uint32_t *dtb_size)
{
    if (file_size < 40 || be32(p) != 0xd00dfeed || be32(p + 20) != 17 ||
        be32(p + 24) > 17)
        return false;
    uint32_t total = be32(p + 4), structure = be32(p + 8), strings = be32(p + 12);
    uint32_t reservations = be32(p + 16), strings_size = be32(p + 32), struct_size = be32(p + 36);
    if (total > file_size || reservations < 40 || reservations & 7 ||
        structure & 3 || structure < reservations || structure - reservations < 16 ||
        strings < structure || strings > total || struct_size > strings - structure ||
        struct_size < 4 || strings_size > total - strings ||
        be32(p + structure + struct_size - 4) != 9)
        return false;
    for (uint32_t i = reservations; i <= structure - 16; i += 16) {
        if (!(be32(p + i) | be32(p + i + 4) | be32(p + i + 8) | be32(p + i + 12))) {
            *dtb_size = total;
            return true;
        }
    }
    return false;
}

const char *load_artifacts(const struct boot_selection *boot, struct boot_artifacts *out)
{
    struct ext fs;
    struct inode root, dir, image, dtb;
    if (!ext_open(boot->root, &fs) || !read_inode(&fs, 2, &root))
        return "ext";
    if (!lookup(&fs, &root, "boot", &dir) || !boot_file(&fs, &dir, "uImage", &image))
        return "kernel-file";
    if (!boot_file(&fs, &dir, boot->dtb, &dtb))
        return "dtb-file";
    uint8_t header[64];
    if (!read_file(&fs, &image, 0, header, sizeof header) || be32(header) != 0x27051956)
        return "kernel-header";
    uint32_t hcrc = be32(header + 4);
    for (unsigned i = 4; i < 8; ++i)
        header[i] = 0;
    if (hcrc != crc32(header, sizeof header) ||
        header[28] != 5 || header[29] != 2 || header[30] != 2 || header[31] != 0)
        return "kernel-header";
    uint32_t size = be32(header + 12), load = be32(header + 16), entry = be32(header + 20);
    if (!size || size > KERNEL_MAX || size != size_of(&image) - sizeof header ||
        load != KERNEL_ADDR || entry != load)
        return "kernel-range";
    uint32_t dtb_file = size_of(&dtb), dtb_size;
    uint8_t *dtb_buf = (uint8_t *)DTB_ADDR, *kernel_buf = (uint8_t *)KERNEL_ADDR;
    if (dtb_file > DTB_MAX || !read_file(&fs, &dtb, 0, dtb_buf, dtb_file) ||
        !dtb_valid(dtb_buf, dtb_file, &dtb_size))
        return "dtb-format";
    if (!read_file(&fs, &image, sizeof header, kernel_buf, size) ||
        crc32(kernel_buf, size) != be32(header + 24))
        return "kernel-data";
    *out = (struct boot_artifacts){entry, size, dtb_size};
    return NULL;
}
