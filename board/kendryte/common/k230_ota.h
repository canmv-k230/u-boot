/* Copyright (c) 2025-2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#ifndef __K230_OTA_H__
#define __K230_OTA_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "k230_atag.h"

#define OTA_META_MAGIC         0x4f544156u  /* Legacy v1 'OTAV' */
#define OTA_META_V2_MAGIC      0x324D544Fu  /* v2 'OTM2' */
#define OTA_META_V2_VERSION    2u
#define OTA_META_BLOCK_SIZE    512u
#define OTA_DEFAULT_MAX_TRIES  3u
#define OTA_DEFAULT_WDT_SEC    30u
/* WDT0 must outlast SPL-to-kernel boot until the kernel feeds it */
#define OTA_MIN_WDT_SEC        10u
/* Longest WDT0 timeout: 2^31 cycles at 24 MHz / 64 (k230_wdt.c TOP = 15) */
#define OTA_MAX_WDT_SEC        5726u

/* ota_meta_v2.global_flags */
#define OTA_GFLAG_FS_TRIAL     (1u << 0) /* FS-only overlay trial active on GOOD slot */
#define OTA_GFLAG_FS_REVERT    (1u << 1) /* FS-only trial exhausted/rolled back: revert overlay */

/* tag_k230_ota.reserved[0] */
#define OTA_ATAG_FS_TRIAL      (1u << 0)
#define OTA_ATAG_FS_REVERT     (1u << 1)

enum ota_slot_state {
	OTA_SLOT_EMPTY = 0,
	OTA_SLOT_TRIAL = 1,
	OTA_SLOT_GOOD  = 2,
	OTA_SLOT_BAD   = 3,
};

enum ota_boot_reason {
	OTA_BOOT_REASON_NORMAL            = 0,
	OTA_BOOT_REASON_TRIAL             = 1,
	OTA_BOOT_REASON_FALLBACK_LOAD_ERR = 2,
	OTA_BOOT_REASON_FALLBACK_TRIES    = 3,
	OTA_BOOT_REASON_FACTORY_DEFAULT   = 4,
};

struct ota_slot_info_v2 {
	uint8_t  state;
	uint8_t  tries_left;
	uint16_t flags;
	uint32_t fw_version;
	uint32_t rollback_index;
	uint32_t reserved0;
	char     fw_ver_str[32];
	uint8_t  manifest_sha256[32];
	uint8_t  reserved1[48];
} __attribute__((packed));

struct ota_meta_v2 {
	uint32_t magic;
	uint16_t struct_version;
	uint16_t struct_size;
	uint64_t seq;

	uint8_t  preferred_slot;
	uint8_t  last_booted_slot;
	uint8_t  last_boot_reason;
	uint8_t  wdt_enable;
	uint16_t wdt_timeout_sec;
	uint16_t global_flags;

	uint32_t min_rollback_index;
	uint8_t  header_pad[36];

	struct ota_slot_info_v2 slots[2];

	uint8_t  fs_tries_left;
	uint8_t  fs_slot;		/* slot the FS-only trial was armed on */
	uint8_t  fs_manifest_sha256[32];
	uint8_t  reserved[154];
	uint32_t crc32;
} __attribute__((packed));

_Static_assert(sizeof(struct ota_slot_info_v2) == 128, "ota_slot_info_v2 must be 128B");
_Static_assert(sizeof(struct ota_meta_v2) == OTA_META_BLOCK_SIZE, "ota_meta_v2 must be 512B");

struct k230_ota_storage_ops {
	int (*read)(uint64_t offset, uint64_t limit, size_t len, void *buf);
	int (*write)(uint64_t offset, uint64_t limit, size_t len, const void *buf);
	uint64_t meta_base;
	uint64_t meta_half_size;
};

struct k230_ota_ctx {
	struct k230_ota_storage_ops storage;
	struct ota_meta_v2 meta;
	int cur_copy;
	bool has_v2;
	bool meta_dirty;
	bool read_only;		/* metadata unreadable (I/O error): never write it this boot */
	uint8_t boot_reason;
	uint8_t fs_boot_flags;	/* OTA_ATAG_FS_* forwarded via tag_k230_ota.reserved[0] */
};

/* Load ping-pong ota_meta_v2 (with v1 fallback / factory default) */
void k230_ota_init(struct k230_ota_ctx *ctx, const struct k230_ota_storage_ops *ops);

/* GOOD, or TRIAL with tries left, and not below the anti-rollback floor */
bool k230_ota_slot_bootable(const struct k230_ota_ctx *ctx, uint8_t slot);

/*
 * Pick the first slot to load (handles exhausted TRIAL retries). Returns -1
 * if no slot may be booted: every slot is EMPTY or below the rollback floor.
 */
int k230_ota_select_initial_slot(struct k230_ota_ctx *ctx);

/*
 * Record that slot failed to load. A TRIAL slot is marked BAD; a GOOD slot is
 * left GOOD so a transient read error cannot permanently downgrade the board.
 * Returns the slot to try next, or -1 if no other slot may be booted (EMPTY
 * or below the rollback floor). An exhausted TRIAL peer is marked BAD first.
 */
int k230_ota_on_load_failed(struct k230_ota_ctx *ctx, uint8_t failed_slot);

/*
 * Persist the boot attempt for slot before it is started. For a TRIAL slot
 * this commits the decremented tries_left; if that write fails the attempt
 * was not recorded and -EIO is returned (booting it could loop forever).
 * *arm_wdt is set when WDT0 should guard this boot.
 */
int k230_ota_prepare_boot(struct k230_ota_ctx *ctx, uint8_t slot, bool *arm_wdt);

/* Arm WDT0 if requested and fill the ATAG for RT-Smart */
void k230_ota_finish_boot(struct k230_ota_ctx *ctx, uint8_t slot, bool arm_wdt,
			  struct tag_k230_ota *tag_out);

/* Commit dirty metadata if all slot load attempts failed */
void k230_ota_flush_on_abort(struct k230_ota_ctx *ctx);

#endif /* __K230_OTA_H__ */
