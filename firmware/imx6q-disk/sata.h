/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef IMX6Q_DISK_SATA_H
#define IMX6Q_DISK_SATA_H
#include <stdbool.h>
#include <stdint.h>
#include "layout.h"

#define SECTOR_SIZE 512
#define SECTOR_BUFFER ((uint8_t *)SECTOR_BUFFER_ADDR)

/* Returns NULL on success or a static serial diagnostic. */
const char *sata_start(uint64_t *capacity);
bool sata_read(uint64_t lba, unsigned sectors, uint8_t *buffer);
bool sata_stop(void);
#endif
