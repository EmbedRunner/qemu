/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef IMX6Q_DISK_DISK_H
#define IMX6Q_DISK_DISK_H
#include "sata.h"
#include <stddef.h>

#define KERNEL_ADDR 0x10008000u
#ifdef DGL_LINUX_FIXTURE
#define KERNEL_MAX (48u * 1024 * 1024)
#else
#define KERNEL_MAX (32u * 1024 * 1024)
#endif
#define DTB_ADDR 0x19000000u
#define DTB_MAX (128u * 1024)
#define NAME_MAX 128
#define BOOTARGS_MAX 1024

struct span { uint32_t start, size; };
struct boot_selection { struct span root; unsigned slot; char dtb[NAME_MAX]; char args[BOOTARGS_MAX]; };
struct boot_artifacts { uint32_t entry, kernel_size, dtb_size; };

uint32_t le16(const uint8_t *p);
uint32_t le32(const uint8_t *p);
uint32_t be32(const uint8_t *p);
uint32_t crc32(const uint8_t *p, uint32_t n);
void copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n);
bool same_bytes(const uint8_t *a, const char *b, uint32_t n);
bool partition_read(struct span part, uint64_t offset, uint8_t *out, uint32_t n);
const char *select_slot(uint64_t capacity, struct boot_selection *boot);
const char *load_artifacts(const struct boot_selection *boot, struct boot_artifacts *artifacts);
const char *prepare_handoff(const char *args, const struct boot_artifacts *boot);
void handoff(const struct boot_artifacts *boot) __attribute__((noreturn));
#endif
