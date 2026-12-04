/* Copyright (c) 2025-2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <asm/cache.h>
#include <common.h>
#include <errno.h>
#include <linux/kernel.h>
#include <stdio.h>
#include <string.h>
#include <u-boot/crc.h>

#include "k230_ota.h"
#include "k230_wdt.h"

struct ota_slot_meta_v1 {
	uint32_t magic;
	uint32_t version;
	uint32_t crc32;
	uint32_t reserved;
	uint8_t  padding[OTA_META_BLOCK_SIZE - 16];
} __attribute__((packed));

static u8 g_ota_meta_io_buf[OTA_META_BLOCK_SIZE] __aligned(ARCH_DMA_MINALIGN);
static u8 g_ota_meta_vfy_buf[OTA_META_BLOCK_SIZE] __aligned(ARCH_DMA_MINALIGN);

static uint32_t k230_ota_meta_v2_crc(const struct ota_meta_v2 *m)
{
	return crc32(0, (const unsigned char *)m, offsetof(struct ota_meta_v2, crc32));
}

static bool k230_ota_meta_v2_valid(const struct ota_meta_v2 *m)
{
	if (m->magic != OTA_META_V2_MAGIC)
		return false;
	if (m->struct_version != OTA_META_V2_VERSION ||
	    m->struct_size != OTA_META_BLOCK_SIZE)
		return false;
	if (m->preferred_slot > 1 ||
	    m->slots[0].state > OTA_SLOT_BAD || m->slots[1].state > OTA_SLOT_BAD)
		return false;
	return k230_ota_meta_v2_crc(m) == m->crc32;
}

static bool k230_ota_meta_v1_valid(const void *raw, uint32_t *pver)
{
	struct ota_slot_meta_v1 tmp;
	uint32_t saved_crc;

	memcpy(&tmp, raw, sizeof(tmp));
	if (tmp.magic != OTA_META_MAGIC)
		return false;

	saved_crc = tmp.crc32;
	tmp.crc32 = 0;
	if (crc32(0, (const unsigned char *)&tmp, sizeof(tmp)) != saved_crc)
		return false;

	*pver = tmp.version;
	return true;
}

static void k230_ota_meta_init_default(struct ota_meta_v2 *m)
{
	memset(m, 0, sizeof(*m));
	m->magic = OTA_META_V2_MAGIC;
	m->struct_version = OTA_META_V2_VERSION;
	m->struct_size = OTA_META_BLOCK_SIZE;
	m->seq = 0;
	m->preferred_slot = 0;
	m->last_booted_slot = 0;
	m->last_boot_reason = OTA_BOOT_REASON_FACTORY_DEFAULT;
	m->wdt_enable = 1;
	m->wdt_timeout_sec = OTA_DEFAULT_WDT_SEC;
	m->slots[0].state = OTA_SLOT_GOOD;
	m->slots[1].state = OTA_SLOT_EMPTY;
}

static int k230_ota_read_copy(const struct k230_ota_ctx *ctx, int copy_idx, void *buf)
{
	uint64_t off;
	int ret;

	if (!ctx->storage.read || ctx->storage.meta_half_size < OTA_META_BLOCK_SIZE)
		return -ENOENT;

	off = ctx->storage.meta_base + (copy_idx ? ctx->storage.meta_half_size : 0);
	ret = ctx->storage.read(off, off + ctx->storage.meta_half_size,
				OTA_META_BLOCK_SIZE, g_ota_meta_io_buf);
	if (ret)
		return ret;

	memcpy(buf, g_ota_meta_io_buf, OTA_META_BLOCK_SIZE);
	return 0;
}

/*
 * Write and read back one copy, twice at most like the kernel. A NAND block
 * whose erase or program fails is retired inside the write itself; the second
 * attempt covers a failed read-back and transient medium errors.
 */
static int k230_ota_write_copy(const struct k230_ota_ctx *ctx, int copy_idx, const void *buf)
{
	uint64_t off;
	int ret = -EIO;

	if (!ctx->storage.write || ctx->storage.meta_half_size < OTA_META_BLOCK_SIZE)
		return -ENOSYS;

	off = ctx->storage.meta_base + (copy_idx ? ctx->storage.meta_half_size : 0);

	for (int attempt = 0; attempt < 2; attempt++) {
		/* Refilled every attempt: the read-back below bounces through it */
		memcpy(g_ota_meta_io_buf, buf, OTA_META_BLOCK_SIZE);
		ret = ctx->storage.write(off, off + ctx->storage.meta_half_size,
					 OTA_META_BLOCK_SIZE, g_ota_meta_io_buf);
		if (ret) {
			printf("K230 ota: write meta copy %d fail at 0x%llx (%d)\n",
			       copy_idx, (unsigned long long)off, ret);
			continue;
		}

		if (k230_ota_read_copy(ctx, copy_idx, g_ota_meta_vfy_buf) == 0 &&
		    memcmp(g_ota_meta_vfy_buf, buf, OTA_META_BLOCK_SIZE) == 0)
			return 0;
		printf("K230 ota: verify meta copy %d failed\n", copy_idx);
		ret = -EIO;
	}

	return ret;
}

/*
 * Write next as the new metadata. ctx->meta only takes it over once it is on
 * flash, so a failed write leaves the in-memory state as it was read.
 */
static int k230_ota_commit_meta(struct k230_ota_ctx *ctx, const struct ota_meta_v2 *next)
{
	struct ota_meta_v2 m;
	int dst_copy = (ctx->cur_copy == 0) ? 1 : 0;
	int ret;

	if (ctx->read_only) {
		printf("K230 ota: metadata unreadable, not writing it this boot\n");
		return -EIO;
	}

	m = *next;
	m.magic = OTA_META_V2_MAGIC;
	m.struct_version = OTA_META_V2_VERSION;
	m.struct_size = OTA_META_BLOCK_SIZE;
	m.seq = ctx->meta.seq + 1;
	m.crc32 = k230_ota_meta_v2_crc(&m);

	ret = k230_ota_write_copy(ctx, dst_copy, &m);
	if (ret) {
		printf("K230 ota: meta commit failed (%d)\n", ret);
		return ret;
	}
	ctx->meta = m;
	ctx->cur_copy = dst_copy;
	ctx->meta_dirty = false;
	return 0;
}

static int k230_ota_commit(struct k230_ota_ctx *ctx)
{
	return k230_ota_commit_meta(ctx, &ctx->meta);
}

static bool k230_ota_rollback_ok(const struct k230_ota_ctx *ctx, uint8_t slot)
{
	return ctx->meta.slots[slot & 1u].rollback_index >= ctx->meta.min_rollback_index;
}

bool k230_ota_slot_bootable(const struct k230_ota_ctx *ctx, uint8_t slot)
{
	const struct ota_slot_info_v2 *s = &ctx->meta.slots[slot & 1u];

	if (!k230_ota_rollback_ok(ctx, slot))
		return false;
	if (s->state == OTA_SLOT_GOOD)
		return true;
	if (s->state == OTA_SLOT_TRIAL && s->tries_left > 0)
		return true;
	return false;
}

void k230_ota_init(struct k230_ota_ctx *ctx, const struct k230_ota_storage_ops *ops)
{
	struct ota_meta_v2 c0, c1;
	bool v0 = false, v1 = false;
	bool io_err = false;

	memset(ctx, 0, sizeof(*ctx));
	memset(&c0, 0, sizeof(c0));
	memset(&c1, 0, sizeof(c1));
	if (ops)
		ctx->storage = *ops;
	ctx->cur_copy = 1; /* First commit writes copy 0 when neither exists */
	ctx->boot_reason = OTA_BOOT_REASON_NORMAL;

	if (k230_ota_read_copy(ctx, 0, &c0) == 0)
		v0 = k230_ota_meta_v2_valid(&c0);
	else
		io_err = true;
	if (k230_ota_read_copy(ctx, 1, &c1) == 0)
		v1 = k230_ota_meta_v2_valid(&c1);
	else
		io_err = true;

	if (v0 && v1) {
		if (c1.seq > c0.seq) {
			ctx->meta = c1;
			ctx->cur_copy = 1;
		} else {
			ctx->meta = c0;
			ctx->cur_copy = 0;
		}
		ctx->has_v2 = true;
		return;
	} else if (v0) {
		ctx->meta = c0;
		ctx->cur_copy = 0;
		ctx->has_v2 = true;
		return;
	} else if (v1) {
		ctx->meta = c1;
		ctx->cur_copy = 1;
		ctx->has_v2 = true;
		return;
	}

	/* Fall back to legacy v1 ('OTAV') metadata or factory default */
	k230_ota_meta_init_default(&ctx->meta);
	ctx->boot_reason = OTA_BOOT_REASON_FACTORY_DEFAULT;
	if (io_err) {
		/*
		 * A copy could not be read, so a valid newer copy may exist: boot
		 * with defaults but never overwrite metadata from this guess.
		 */
		printf("K230 ota: metadata read error, booting read-only defaults\n");
		ctx->read_only = true;
		return;
	}
	{
		uint32_t ver_a = 0, ver_b = 0;
		bool leg_a = k230_ota_meta_v1_valid(&c0, &ver_a);
		bool leg_b = k230_ota_meta_v1_valid(&c1, &ver_b);

		if (leg_a || leg_b) {
			ctx->boot_reason = OTA_BOOT_REASON_NORMAL;
			ctx->meta.last_boot_reason = OTA_BOOT_REASON_NORMAL;
			ctx->meta.slots[0].state = leg_a ? OTA_SLOT_GOOD : OTA_SLOT_EMPTY;
			ctx->meta.slots[0].fw_version = ver_a;
			ctx->meta.slots[1].state = leg_b ? OTA_SLOT_GOOD : OTA_SLOT_EMPTY;
			ctx->meta.slots[1].fw_version = ver_b;
			/* Same choice the v1 SPL made: higher version, A on a tie */
			ctx->meta.preferred_slot = (leg_b && (!leg_a || ver_b > ver_a)) ? 1 : 0;
			ctx->meta.last_booted_slot = ctx->meta.preferred_slot;
		}
	}
}

/* A TRIAL slot without tries left is BAD; record it so it is never armed again */
static void k230_ota_retire_exhausted(struct k230_ota_ctx *ctx, uint8_t slot)
{
	struct ota_slot_info_v2 *s = &ctx->meta.slots[slot & 1u];

	if (s->state == OTA_SLOT_TRIAL && s->tries_left == 0) {
		printf("K230 ota: slot %c trial tries exhausted, marking BAD\n",
		       (slot & 1u) ? 'B' : 'A');
		s->state = OTA_SLOT_BAD;
		ctx->meta_dirty = true;
	}
}

/*
 * Slot that may still be tried when nothing is formally bootable: it must
 * hold an image (not EMPTY: contents undefined) and must not be below the
 * anti-rollback floor, which no fallback path may bypass.
 */
static bool k230_ota_last_resort_ok(const struct k230_ota_ctx *ctx, uint8_t slot)
{
	return ctx->meta.slots[slot & 1u].state != OTA_SLOT_EMPTY &&
	       k230_ota_rollback_ok(ctx, slot);
}

int k230_ota_select_initial_slot(struct k230_ota_ctx *ctx)
{
	uint8_t cand = ctx->meta.preferred_slot & 1u;
	uint8_t peer = cand ^ 1u;
	struct ota_slot_info_v2 *cs = &ctx->meta.slots[cand];

	if (k230_ota_slot_bootable(ctx, cand))
		return cand;

	if (cs->state == OTA_SLOT_TRIAL && cs->tries_left == 0) {
		k230_ota_retire_exhausted(ctx, cand);
		ctx->boot_reason = OTA_BOOT_REASON_FALLBACK_TRIES;
	}

	if (k230_ota_slot_bootable(ctx, peer)) {
		printf("K230 ota: slot %c not bootable (state=%u rb=%u/%u), using %c\n",
		       cand ? 'B' : 'A', cs->state, cs->rollback_index,
		       ctx->meta.min_rollback_index, peer ? 'B' : 'A');
		ctx->meta.preferred_slot = peer;
		ctx->meta_dirty = true;
		if (ctx->boot_reason != OTA_BOOT_REASON_FALLBACK_TRIES)
			ctx->boot_reason = OTA_BOOT_REASON_FALLBACK_LOAD_ERR;
		return peer;
	}

	/* Neither slot is formally bootable: try one anyway rather than not booting */
	k230_ota_retire_exhausted(ctx, peer);
	if (k230_ota_last_resort_ok(ctx, cand) || k230_ota_last_resort_ok(ctx, peer)) {
		uint8_t s = k230_ota_last_resort_ok(ctx, cand) ? cand : peer;

		printf("K230 ota: no bootable slot in metadata, trying %c as last resort\n",
		       s ? 'B' : 'A');
		return s;
	}

	printf("K230 ota: no slot may be booted (A: state=%u rb=%u, B: state=%u rb=%u, floor=%u)\n",
	       ctx->meta.slots[0].state, ctx->meta.slots[0].rollback_index,
	       ctx->meta.slots[1].state, ctx->meta.slots[1].rollback_index,
	       ctx->meta.min_rollback_index);
	return -1;
}

int k230_ota_on_load_failed(struct k230_ota_ctx *ctx, uint8_t failed_slot)
{
	uint8_t slot = failed_slot & 1u;
	uint8_t peer = slot ^ 1u;
	struct ota_slot_info_v2 *s = &ctx->meta.slots[slot];

	if (s->state == OTA_SLOT_TRIAL) {
		s->state = OTA_SLOT_BAD;
		s->tries_left = 0;
		if (ctx->meta.preferred_slot == slot)
			ctx->meta.preferred_slot = peer;
		ctx->meta_dirty = true;
	}
	/* GOOD slots stay GOOD: retry them next boot, fall back for this one */
	ctx->boot_reason = OTA_BOOT_REASON_FALLBACK_LOAD_ERR;

	/* An exhausted TRIAL peer may still be tried, but as BAD (no WDT trial) */
	k230_ota_retire_exhausted(ctx, peer);
	if (ctx->meta.slots[peer].state == OTA_SLOT_EMPTY) {
		printf("K230 ota: slot %c is EMPTY, nothing to fall back to\n", peer ? 'B' : 'A');
		return -1;
	}
	if (!k230_ota_rollback_ok(ctx, peer)) {
		printf("K230 ota: slot %c is below the anti-rollback floor, not booting it\n",
		       peer ? 'B' : 'A');
		return -1;
	}
	return peer;
}

int k230_ota_prepare_boot(struct k230_ota_ctx *ctx, uint8_t slot, bool *arm_wdt)
{
	*arm_wdt = false;
	ctx->fs_boot_flags = 0;
	slot &= 1u;

	if (ctx->meta.slots[slot].state == OTA_SLOT_TRIAL) {
		struct ota_meta_v2 next = ctx->meta;

		/* Staged in a copy: if the write fails, the try is not spent */
		if (next.slots[slot].tries_left > 0)
			next.slots[slot].tries_left--;
		next.last_booted_slot = slot;
		next.last_boot_reason = OTA_BOOT_REASON_TRIAL;
		ctx->boot_reason = OTA_BOOT_REASON_TRIAL;
		if (k230_ota_commit_meta(ctx, &next) != 0)
			return -EIO;
		*arm_wdt = (ctx->meta.wdt_enable != 0);
		return 0;
	}

	/* FS-only trial on the GOOD slot it was armed for: guard with WDT0 and
	 * count retries; when exhausted, request userspace FS overlay revert
	 * without marking the working firmware slot BAD. Booting the other slot
	 * (fallback after a load error) leaves the trial for that slot alone. */
	if (ctx->meta.slots[slot].state == OTA_SLOT_GOOD &&
	    (ctx->meta.global_flags & OTA_GFLAG_FS_TRIAL) &&
	    (ctx->meta.fs_slot & 1u) == slot) {
		struct ota_meta_v2 next = ctx->meta;

		next.last_booted_slot = slot;
		if (next.fs_tries_left > 0) {
			next.fs_tries_left--;
			next.last_boot_reason = OTA_BOOT_REASON_TRIAL;
			if (k230_ota_commit_meta(ctx, &next) == 0) {
				ctx->boot_reason = OTA_BOOT_REASON_TRIAL;
				ctx->fs_boot_flags = OTA_ATAG_FS_TRIAL;
				*arm_wdt = (ctx->meta.wdt_enable != 0);
				return 0;
			}
			/* Without a recorded attempt, revert the overlay before boot.py runs. */
			ctx->fs_boot_flags = OTA_ATAG_FS_REVERT;
			printf("K230 ota: FS-trial meta write failed, requesting FS revert without WDT\n");
			return 0;
		}
		printf("K230 ota: FS-only trial tries exhausted, requesting FS overlay revert\n");
		next.global_flags &= ~OTA_GFLAG_FS_TRIAL;
		next.global_flags |= OTA_GFLAG_FS_REVERT;
		next.last_boot_reason = OTA_BOOT_REASON_FALLBACK_TRIES;
		ctx->boot_reason = OTA_BOOT_REASON_FALLBACK_TRIES;
		ctx->fs_boot_flags = OTA_ATAG_FS_REVERT;
		(void)k230_ota_commit_meta(ctx, &next);
		return 0;
	}

	if (ctx->meta.global_flags & OTA_GFLAG_FS_REVERT)
		ctx->fs_boot_flags = OTA_ATAG_FS_REVERT;

	/* Recorded in flash only when another change already needs a write */
	ctx->meta.last_booted_slot = slot;
	ctx->meta.last_boot_reason = ctx->boot_reason;
	if (ctx->meta_dirty && !ctx->read_only)
		(void)k230_ota_commit(ctx);
	return 0;
}

void k230_ota_finish_boot(struct k230_ota_ctx *ctx, uint8_t slot, bool arm_wdt,
			  struct tag_k230_ota *tag_out)
{
	uint16_t sec = ctx->meta.wdt_timeout_sec;

	slot &= 1u;

	/* 0 selects the default; anything shorter would reset every trial. The
	 * ATAG reports this value, the timeout WDT0 is actually armed with. */
	if (sec == 0)
		sec = OTA_DEFAULT_WDT_SEC;
	else if (sec < OTA_MIN_WDT_SEC)
		sec = OTA_MIN_WDT_SEC;
	else if (sec > OTA_MAX_WDT_SEC)
		sec = OTA_MAX_WDT_SEC;

	if (arm_wdt && k230_wdt_arm(K230_WDT0, sec) != 0)
		arm_wdt = false;

	if (tag_out) {
		memset(tag_out, 0, sizeof(*tag_out));
		tag_out->booted_slot = slot;
		tag_out->slot_state = ctx->meta.slots[slot].state;
		tag_out->boot_reason = ctx->boot_reason;
		tag_out->tries_left = (ctx->fs_boot_flags & OTA_ATAG_FS_TRIAL)
				      ? ctx->meta.fs_tries_left
				      : ctx->meta.slots[slot].tries_left;
		tag_out->wdt0_armed = arm_wdt ? 1 : 0;
		tag_out->reserved[0] = ctx->fs_boot_flags;
		tag_out->wdt_timeout_sec = sec;
		tag_out->flags = ctx->meta.slots[slot].flags;
		tag_out->fw_version = ctx->meta.slots[slot].fw_version;
		memcpy(tag_out->fw_ver_str, ctx->meta.slots[slot].fw_ver_str,
		       sizeof(tag_out->fw_ver_str));
		tag_out->fw_ver_str[sizeof(tag_out->fw_ver_str) - 1] = '\0';
	}

	printf("K230 ota: booting slot %c state=%u reason=%u ver=%u tries=%u wdt0=%u fs=0x%x\n",
	       slot ? 'B' : 'A', ctx->meta.slots[slot].state,
	       ctx->boot_reason, ctx->meta.slots[slot].fw_version,
	       (ctx->fs_boot_flags & OTA_ATAG_FS_TRIAL)
	       ? ctx->meta.fs_tries_left : ctx->meta.slots[slot].tries_left,
	       arm_wdt ? 1u : 0u, ctx->fs_boot_flags);
}

void k230_ota_flush_on_abort(struct k230_ota_ctx *ctx)
{
	if (ctx->meta_dirty)
		(void)k230_ota_commit(ctx);
}
