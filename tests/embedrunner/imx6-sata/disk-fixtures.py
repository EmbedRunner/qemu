#!/usr/bin/env python3
"""Generate deterministic, public, synthetic MBR/FAT32/ext2 A/B disk fixtures."""
import argparse
import binascii
import struct
import sys
from pathlib import Path

SECTOR = 512
P1, N1 = 2048, 67584
P2, NROOT = P1 + N1, 8192
P3 = P2 + NROOT
P4 = P3 + NROOT
P5 = P4 + 2048
N5 = 8192
TOTAL = P5 + N5


def u32(value):
    return struct.pack(">I", value)


def fdt(slot):
    """Minimal valid version-17 DTB with slot identity and an empty chosen node."""
    strings = b"compatible\0model\0"
    body = bytearray()
    def token(n): body.extend(u32(n))
    def padded(value):
        body.extend(value)
        body.extend(bytes(-len(body) % 4))
    def prop(name_offset, value):
        token(3); body.extend(u32(len(value)) + u32(name_offset)); padded(value)
    token(1); padded(b"\0")
    prop(0, b"dgl,synthetic-imx6q\0")
    prop(11, f"Synthetic slot {slot}".encode() + b"\0")
    token(1); padded(b"chosen\0"); token(2)
    token(2); token(9)
    reserve = bytes(16)
    offset = 40 + len(reserve)
    header = struct.pack(">10I", 0xd00dfeed, offset + len(body) + len(strings), offset,
                         offset + len(body), 40, 17, 16, 0, len(strings), len(body))
    return header + reserve + body + strings


def fdt_blob(body, strings, strings_size=None):
    """Version-17 DTB from a structure block and a strings block."""
    reserve = bytes(16)
    offset = 40 + len(reserve)
    size = len(strings) if strings_size is None else strings_size
    header = struct.pack(">10I", 0xd00dfeed, offset + len(body) + len(strings), offset,
                         offset + len(body), 40, 17, 16, 0, size, len(body))
    return header + reserve + bytes(body) + strings


def malformed_fdt(slot, case):
    """A DTB that the ROM must reject: the first two fail the load-time format
    check in both builds, the others the handoff build's rebuild of the tree."""
    good = bytearray(fdt(slot))
    if case == "dtb-bad-offset":
        struct.pack_into(">I", good, 12, len(good) + 4)  # strings past totalsize
        return bytes(good)
    if case == "dtb-truncated":
        size = struct.unpack_from(">I", good, 36)[0]
        struct.pack_into(">I", good, 36, size - 4)  # structure ends before FDT_END
        return bytes(good)
    strings = b"compatible\0model\0"
    body = bytearray()
    def token(n): body.extend(u32(n))
    def padded(value):
        body.extend(value)
        body.extend(bytes(-len(body) % 4))
    def prop(name_offset, value):
        token(3); body.extend(u32(len(value)) + u32(name_offset)); padded(value)
    def node(name, props=()):
        token(1); padded(name + b"\0")
        for name_offset, value in props: prop(name_offset, value)
        token(2)
    token(1); padded(b"\0")
    prop(0, b"dgl,synthetic-imx6q\0")
    if case == "dtb-unterminated-string":
        # The model property's name is the last string, without its NUL.
        prop(11, f"Synthetic slot {slot}".encode() + b"\0")
        token(2); token(9)
        return fdt_blob(body, b"compatible\0model", len(b"compatible\0model"))
    prop(11, f"Synthetic slot {slot}".encode() + b"\0")
    if case == "dtb-unterminated-node":
        # A child name without its own NUL runs into the FDT_END token. The
        # token's first byte ends the name, so the ROM rejects the tree when
        # the structure ends inside the node. (A name with no NUL at all
        # cannot pass the load-time FDT_END check.)
        token(1); body.extend(b"chosenXY"); token(9)
        return fdt_blob(body, strings)
    if case == "dtb-duplicate-chosen":
        node(b"chosen"); node(b"chosen")
    elif case == "dtb-duplicate-memory":
        node(b"memory"); node(b"memory@10000000")
    else:
        raise ValueError(f"unknown DTB case {case}")
    token(2); token(9)
    return fdt_blob(body, strings)


def zimage(slot, size=307200):
    """Synthetic payload that passes the ROM's zImage header check and then
    spins in place after handoff (ARM `b .`)."""
    data = bytearray((f"DGL_SLOT_{slot}".encode() * (size // 10 + 1))[:size])
    struct.pack_into("<I", data, 0, 0xeafffffe)
    struct.pack_into("<III", data, 36, 0x016f2818, 0, size)
    return bytes(data)


def uimage(payload, unsafe=False):
    load = 0x08000000 if unsafe else 0x10008000
    data_crc = binascii.crc32(payload) & 0xffffffff
    header = struct.pack(">7I4B32s", 0x27051956, 0, 0, len(payload), load, load, data_crc,
                         5, 2, 2, 0, b"Linux-DGL-fixture")
    crc = binascii.crc32(header) & 0xffffffff
    return header[:4] + u32(crc) + header[8:] + payload


def rootfs(slot, payload, dtb, missing, linux=False):
    """Construct a one-group ext2 filesystem with classic block maps."""
    bs, blocks, inodes = (4096, 12288, 256) if linux else (1024, 4096, 256)
    first = 0 if linux else 1
    bitmap, inode_bitmap, inode_table = first + 2, first + 3, first + 4
    image = bytearray(bs * blocks)
    next_block = inode_table + (inodes * 128 + bs - 1) // bs
    allocated = set(range(next_block))
    used_inodes = set(range(1, 12))

    def alloc(data=b""):
        nonlocal next_block
        if next_block >= blocks:
            raise ValueError("root fixture capacity exceeded")
        n = next_block; next_block += 1; allocated.add(n)
        image[n * bs:n * bs + len(data)] = data
        return n

    def inode(number, mode, size, pointers, links=1, sectors=0, inline=None):
        used_inodes.add(number)
        offset = inode_table * bs + (number - 1) * 128
        struct.pack_into("<HHI", image, offset, mode, 0, size)
        struct.pack_into("<HHI", image, offset + 24, 0, links, sectors)
        if inline is not None:
            image[offset + 40:offset + 40 + len(inline)] = inline
        else:
            struct.pack_into("<15I", image, offset + 40, *(pointers + [0] * (15 - len(pointers))))

    def directory(entries):
        result = bytearray(bs)
        at = 0
        for i, (ino, name, kind) in enumerate(entries):
            name = name.encode()
            length = (8 + len(name) + 3) & ~3 if i < len(entries) - 1 else bs - at
            struct.pack_into("<IHBB", result, at, ino, length, len(name), kind)
            result[at + 8:at + 8 + len(name)] = name
            at += length
        return bytes(result)

    root_entries = [(2, ".", 2), (2, "..", 2), (12, "boot", 2)]
    if linux: root_entries.append((16, "slot-marker", 1))
    root = alloc(directory(root_entries))
    entries = [(12, ".", 2), (2, "..", 2)]
    if missing != "missing-kernel":
        entries += [(13, "uImage", 7), (14, "uImage-fixture", 1)]
    if missing != "missing-dtb":
        entries += [(15, "imx6q-fixture.dtb", 1)]
    boot = alloc(directory(entries))
    inode(2, 0o40755, bs, [root], links=3, sectors=bs // 512)
    inode(12, 0o40755, bs, [boot], links=2, sectors=bs // 512)
    if missing != "missing-kernel":
        # symlink-loop: the alias names itself, so resolution never ends.
        target = b"uImage" if missing == "symlink-loop" else b"uImage-fixture"
        inode(13, 0o120777, len(target), [], inline=target)

    def regular(number, content):
        data_blocks = [alloc(content[i:i + bs]) for i in range(0, len(content), bs)]
        pointers = data_blocks[:12] + [0, 0, 0]
        overhead = 0
        remaining = data_blocks[12:]
        def table(values):
            nonlocal overhead
            overhead += 1
            return alloc(struct.pack(f"<{bs // 4}I", *(values + [0] * (bs // 4 - len(values)))))
        if remaining:
            pointers[12] = table(remaining[:bs // 4]); remaining = remaining[bs // 4:]
        if remaining:
            leaves = [table(remaining[i:i + bs // 4]) for i in range(0, len(remaining), bs // 4)]
            if len(leaves) > bs // 4: raise ValueError("artifact exceeds double-indirect fixture limit")
            pointers[13] = table(leaves)
        inode(number, 0o100644, len(content), pointers, sectors=(bs // 512) * (len(data_blocks) + overhead))

    if missing != "missing-kernel":
        regular(14, payload)
        # Corrupt the kernel's single-indirect block map (blocks 12 and up).
        pointers = inode_table * bs + 13 * 128 + 40
        indirect = struct.unpack_from("<I", image, pointers + 48)[0]
        if missing == "ext-sparse-indirect":
            struct.pack_into("<I", image, pointers + 48, 0)
        elif missing == "ext-indirect-range":
            struct.pack_into("<I", image, pointers + 48, blocks)
        elif missing == "ext-sparse-entry":
            struct.pack_into("<I", image, indirect * bs + 4 * 5, 0)
        elif missing == "ext-entry-range":
            struct.pack_into("<I", image, indirect * bs + 4 * 5, blocks + 7)
        if missing in ("ext-sparse-indirect", "ext-sparse-entry"):
            # Make the uImage CRCs match the file with its hole read as zeros
            # (Linux semantics), so only the ROM's hole check can reject it.
            holes = range(12, 12 + bs // 4) if missing == "ext-sparse-indirect" else (17,)
            data = bytearray(payload)
            for n in holes: data[n * bs:(n + 1) * bs] = bytes(len(data[n * bs:(n + 1) * bs]))
            header = bytearray(data[:64])
            struct.pack_into(">I", header, 24, binascii.crc32(data[64:]) & 0xffffffff)
            struct.pack_into(">I", header, 4, 0)
            struct.pack_into(">I", header, 4, binascii.crc32(header) & 0xffffffff)
            head = struct.unpack_from("<I", image, pointers)[0]  # file block 0
            image[head * bs:head * bs + 64] = header
    if missing != "missing-dtb": regular(15, dtb)
    if linux: regular(16, f"DGL_ROOT_SLOT_{slot}\n".encode())
    journal = missing.startswith("journal-")
    if journal:
        original = bytes(image[boot * bs:(boot + 1) * bs])
        log = [bytearray(bs) for _ in range(8)]
        uuid = bytes([slot]) * 16
        start = 6 if missing == "journal-wrap" else 1
        struct.pack_into(">12I", log[0], 0, 0xc03b3998, 4, 0, bs, 8, 1, 41, start, 0, 0, 1, 0)
        log[0][48:64] = uuid
        struct.pack_into(">I", log[0], 64, 1)
        def at(n): return 1 + (start - 1 + n) % 7
        struct.pack_into(">5I", log[at(0)], 0, 0xc03b3998, 1, 41, boot, 8)
        log[at(0)][20:36] = uuid
        log[at(1)][:] = original
        struct.pack_into(">3I", log[at(2)], 0, 0xc03b3998, 2, 41)
        if missing in ("journal-committed", "journal-wrap"):
            image[boot * bs:(boot + 1) * bs] = bytes(bs)
        elif missing == "journal-incomplete":
            log[at(1)][:] = bytes(bs)
            log[at(2)][:] = bytes(bs)
        elif missing == "journal-revoke":
            log[at(1)][:] = bytes(bs)
            struct.pack_into(">5I", log[at(3)], 0, 0xc03b3998, 5, 42, 20, boot)
            struct.pack_into(">3I", log[at(4)], 0, 0xc03b3998, 2, 42)
        elif missing == "journal-block-zero":
            # Block zero is legal (and contains the superblock for 4K ext).
            # Classic internal journals can carry zero tag UUIDs.
            log[at(0)][:] = bytes(bs)
            struct.pack_into(">5I", log[at(0)], 0, 0xc03b3998, 1, 41, 0, 0)
            struct.pack_into(">2I", log[at(0)], 36, boot, 10)
            log[at(1)][:] = bytes(image[:bs])
            log[at(2)][:] = original
            struct.pack_into(">3I", log[at(3)], 0, 0xc03b3998, 2, 41)
            image[boot * bs:(boot + 1) * bs] = bytes(bs)
        elif missing == "journal-bad-target":
            struct.pack_into(">I", log[at(0)], 12, blocks)
        elif missing == "journal-bad-uuid":
            log[0][48] ^= 1
        elif missing == "journal-checksum":
            struct.pack_into(">I", log[0], 40, 9)
        regular(8, b"".join(log))
    for n in allocated:
        if n >= first: image[bitmap * bs + (n - first) // 8] |= 1 << ((n - first) % 8)
    for n in range(blocks, first + bs * 8):
        image[bitmap * bs + (n - first) // 8] |= 1 << ((n - first) % 8)
    for n in used_inodes: image[inode_bitmap * bs + (n - 1) // 8] |= 1 << ((n - 1) % 8)
    for n in range(inodes + 1, bs * 8 + 1): image[inode_bitmap * bs + (n - 1) // 8] |= 1 << ((n - 1) % 8)
    free_blocks = blocks - len(allocated)
    free_inodes = inodes - len(used_inodes)
    sb = 1024
    for off, value in [(0, inodes), (4, blocks), (8, 0), (12, free_blocks), (16, free_inodes),
                       (20, first), (24, 2 if linux else 0), (28, 2 if linux else 0), (32, bs * 8), (36, bs * 8), (40, inodes),
                       (44, 0), (48, 0), (64, 0), (68, 0), (76, 1), (84, 11),
                       (92, 0), (96, 2), (100, 0)]:
        struct.pack_into("<I", image, sb + off, value)
    for off, value in [(52, 0), (54, 0xffff), (56, 0xef53), (58, 1), (60, 1), (62, 0), (88, 128)]:
        struct.pack_into("<H", image, sb + off, value)
    image[sb + 104:sb + 120] = bytes([slot]) * 16
    if journal:
        struct.pack_into("<H", image, sb + 58, 0)
        # journal-no-feature: needs recovery, but has_journal is not set.
        struct.pack_into("<II", image, sb + 92, 0 if missing == "journal-no-feature" else 4, 6)
        struct.pack_into("<I", image, sb + 224, 8)
    struct.pack_into("<IIIHHH", image, (first + 1) * bs, bitmap, inode_bitmap, inode_table, free_blocks, free_inodes, 2)
    return image


def fat32(slot, corrupt, case="valid", append="console=ttymxc0,115200 ro"):
    """FAT32 with a single 8192-byte short-name root file UBOOT.ENV."""
    reserved, fats, fat_sectors = 32, 2, 520
    data_sector = reserved + fats * fat_sectors
    boot = bytearray(512)
    boot[:3] = b"\xeb\x58\x90"; boot[3:11] = b"DGLFAT32"
    struct.pack_into("<HBHBHHBHHHII", boot, 11, 512, 1, reserved, fats, 0, 0, 0xf8, 0, 63, 255, P1, N1)
    struct.pack_into("<IHHIHH", boot, 36, fat_sectors, 0, 0, 2, 1, 6)
    boot[64] = 0x80; boot[66] = 0x29
    struct.pack_into("<I", boot, 67, 0x44474c01)
    boot[71:82] = b"DGLBOOT    "; boot[82:90] = b"FAT32   "; boot[510:512] = b"\x55\xaa"
    info = bytearray(512); struct.pack_into("<I", info, 0, 0x41615252)
    struct.pack_into("<III", info, 484, 0x61417272, 0xffffffff, 0xffffffff)
    struct.pack_into("<I", info, 508, 0xaa550000)
    fat = bytearray(fat_sectors * 512)
    struct.pack_into("<III", fat, 0, 0x0ffffff8, 0xffffffff, 0x0fffffff)
    for cluster in range(3, 19): struct.pack_into("<I", fat, cluster * 4, cluster + 1 if cluster < 18 else 0x0fffffff)
    root = bytearray(512); root[:11] = b"UBOOT   ENV"; root[11] = 0x20
    struct.pack_into("<HHI", root, 20, 0, 0, 0)  # cluster high, timestamp fields reset below
    struct.pack_into("<H", root, 26, 3); struct.pack_into("<I", root, 28, 8192)
    extra = {}
    if case == "fat-dir-cycle":
        # The root directory continues into cluster 19, which links to itself
        # and holds only deleted entries, so no end marker is ever found.
        for k in range(32, 512, 32): root[k] = 0xe5
        deleted = bytearray(512)
        for k in range(0, 512, 32): deleted[k] = 0xe5
        struct.pack_into("<I", fat, 2 * 4, 19)
        struct.pack_into("<I", fat, 19 * 4, 19)
        extra[17] = bytes(deleted)  # cluster 19 is data sector 17
    if case == "fat-file-cycle":
        struct.pack_into("<I", fat, 10 * 4, 4)
    if case == "fat-next-range":
        struct.pack_into("<I", fat, 10 * 4, 0x0fff0000)
    if case == "fat-start-range":
        struct.pack_into("<HH", root, 20, 0x0fff, 0)
    values = [f"mender_boot_part={slot}", "upgrade_available=0", "cpu=q",
              "sataboot=load ${mender_uboot_root} ${fdtaddr} /boot/imx6${cpu}-fixture.dtb;",
              f"cmdline_append={append}", "silopresent=1", "sata_retries=0"]
    if case == "missing-args": values.pop(4)
    if case == "missing-silo": values.pop(5)
    if case == "missing-retries": values.pop(6)
    if case == "duplicate-args": values.append(values[4])
    if case == "duplicate-silo": values.append(values[5])
    if case == "duplicate-retries": values.append(values[6])
    if case == "boundary-args": values[4] = "cmdline_append=" + "x" * 965
    if case == "overflow-args": values[4] = "cmdline_append=" + "x" * 966
    if case == "oversized-args": values[4] = "cmdline_append=" + "x" * 1024
    if case == "empty-args": values[4] = "cmdline_append="
    if case == "control-args": values[4] += "\ncorrupt"
    if case == "expansion-args": values[4] += " ${unknown}"
    if case == "invalid-silo": values[5] = "silopresent=yes"
    if case == "invalid-retries": values[6] = "sata_retries=-1"
    if case == "oversized-retries": values[6] = "sata_retries=12345678901"
    if case == "duplicate-slot": values.append(values[0])
    if case == "duplicate-upgrade": values.append(values[1])
    if case == "duplicate-cpu": values.append(values[2])
    if case == "duplicate-sataboot": values.append(values[3])
    if case == "upgrade-active": values[1] = "upgrade_available=1"
    env = ("\0".join(values) + "\0\0").encode()
    data = env + bytes(8188 - len(env))
    checksum = binascii.crc32(data) & 0xffffffff
    if corrupt: checksum ^= 1
    if case == "fat-file-cycle":
        # The cyclic chain reads clusters 3..10, 4..10, 4; give that read a
        # matching CRC, so only the ROM's chain check can reject it.
        sectors = (bytes(4) + data)
        def cluster(n): return sectors[(n - 3) * 512:(n - 2) * 512]
        read = b"".join(cluster(n) for n in [*range(3, 11), *range(4, 11), 4])
        checksum = binascii.crc32(read[4:]) & 0xffffffff
    return boot, info, fat, data_sector, root, struct.pack("<I", checksum) + data, extra


def entry(kind, start, count):
    return struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", kind, b"\xfe\xff\xff", start, count)


def write_disk(path, slot, case, payloads, dtbs, linux=False, append="console=ttymxc0,115200 ro"):
    root_sectors = 98304 if linux else NROOT
    p3, p4 = P2 + root_sectors, P2 + 2 * root_sectors
    p5, total = p4 + 2048, p4 + 2048 + N5
    with path.open("wb") as out:
        out.truncate(total * SECTOR)
        def write(lba, data): out.seek(lba * SECTOR); out.write(data)
        bad_start = total + 1 if case == "invalid-geometry" else P2
        mbr = bytearray(512)
        mbr[446:510] = (entry(0x0c, P1, N1) + entry(0x83, bad_start, root_sectors)
                         + entry(0x83, p3, root_sectors) + entry(0x0f, p4, total - p4))
        mbr[510:512] = b"\x55\xaa"; write(0, mbr)
        ebr = bytearray(512); ebr[446:462] = entry(0x83, p5 - p4, N5); ebr[510:512] = b"\x55\xaa"; write(p4, ebr)
        boot, info, fat, data_start, root, env, extra = fat32(slot, case == "corrupt-env", case, append)
        write(P1, boot); write(P1 + 1, info); write(P1 + 6, boot); write(P1 + 7, info)
        write(P1 + 32, fat); write(P1 + 32 + 520, fat)
        write(P1 + data_start, root); write(P1 + data_start + 1, env)
        for sector, data in extra.items(): write(P1 + data_start + sector, data)
        for number, start in ((2, P2), (3, p3)):
            payload = payloads[number] if payloads[number] is not None else (f"DGL_SLOT_{number}".encode() * 30720)[:307200]
            dtb = dtbs[number] if dtbs[number] is not None else fdt(number)
            if case.startswith("dtb-") and number == slot:
                dtb = malformed_fdt(number, case)
            missing = case if number == slot else "valid"
            write(start, rootfs(number, uimage(payload, case == "unsafe-load" and number == slot), dtb, missing, linux))
        write(p5, rootfs(5, uimage(b"DGL_DATA"), fdt(5), "valid"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--linux-fixture", action="store_true", help="48 MiB 4 KiB-block roots for public Linux/initramfs payload")
    parser.add_argument("--slot", type=int, choices=(2, 3), default=2)
    parser.add_argument("--case", default="valid",
                        help="fixture case, e.g. valid, corrupt-env, missing-kernel, fat-dir-cycle, "
                             "ext-sparse-indirect, symlink-loop, duplicate-slot, dtb-truncated "
                             "(see boot-artifacts.py for the full list)")
    parser.add_argument("--cmdline-append", default="console=ttymxc0,115200 ro")
    for slot in (2, 3):
        parser.add_argument(f"--payload{slot}", type=Path)
        parser.add_argument(f"--dtb{slot}", type=Path)
    args = parser.parse_args()
    payloads = {n: getattr(args, f"payload{n}").read_bytes() if getattr(args, f"payload{n}") else None for n in (2, 3)}
    dtbs = {n: getattr(args, f"dtb{n}").read_bytes() if getattr(args, f"dtb{n}") else None for n in (2, 3)}
    write_disk(args.output, args.slot, args.case, payloads, dtbs, args.linux_fixture, args.cmdline_append)
    print(f"{args.output}: slot={args.slot} case={args.case} sectors={P2 + (98304 if args.linux_fixture else NROOT) * 2 + 2048 + N5}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
