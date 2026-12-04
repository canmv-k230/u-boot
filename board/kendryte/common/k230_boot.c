/* Copyright (c) 2025, Canaan Bright Sight Co., Ltd
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
 * CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#include <asm/asm.h>
#include <asm/cache.h>
#include <asm/io.h>
#include <asm/spl.h>
#include <asm/types.h>
#include <command.h>
#include <common.h>
#include <cpu_func.h>
#include <dm/device-internal.h>
#include <dm/read.h>
#include <dm/uclass.h>
#include <gzip.h>
#include <image.h>
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/mtd/mtd.h>
#include <lmb.h>
#include <mmc.h>
#include <nand.h>
#include <spi.h>
#include <spi_flash.h>
#include <spl.h>
#include <stdint.h>
#include <stdio.h>

#include <u-boot/crc.h>

#include "board_common.h"
#include "secure_boot_config_autogen.h"

#include "k230_atag.h"
#include "k230_ota.h"

#include "kendryte/pufs/pufs_ecp/pufs_ecp.h"
#include "kendryte/pufs/pufs_hmac/pufs_hmac.h"
#include "kendryte/pufs/pufs_rt/pufs_rt.h"
#include "kendryte/pufs/pufs_sm2/pufs_sm2.h"
#include "kendryte/pufs/pufs_sp38a/pufs_sp38a.h"
#include "kendryte/pufs/pufs_sp38d/pufs_sp38d.h"

/* TOC (Table of Contents) 定义 */
#define K230_TOC_OFFSET        0xe0000
#define K230_TOC_SECTOR        (K230_TOC_OFFSET / 512)
#define K230_TOC_MAX_ENTRIES   16
#define K230_TOC_ENTRY_SIZE    64

#define K230_BOOT_CORE_SHIFT        (0x1)
#define K230_BOOT_CORE_MASK         (0x3 << K230_BOOT_CORE_SHIFT) 
#define K230_BOOT_FLAG_SHIFT        (0x0)
#define K230_BOOT_FLAG_MASK         (0x1 << K230_BOOT_FLAG_SHIFT) 

struct k230_toc_entry {
    char name[32];
    uint64_t offset;
    uint64_t size;
    uint8_t load;
    uint8_t boot;
    uint8_t pading[10];
    uint32_t load_addr;
} __attribute__((packed, aligned(64)));

struct k230_toc {
	uint32_t entry_count;
	struct k230_toc_entry entries[K230_TOC_MAX_ENTRIES];
};

static struct k230_toc toc;
static uint64_t rtapp_load_addr, rtapp_size, rttapp_loaded = 0;
#if defined(CONFIG_MMC)
static struct blk_desc *pblk_desc;
#endif

#define K230_DISABLE_NONE_SECURITY_MASK	0x1U
#define K230_GCM_IV_LEN			12U
#define K230_GCM_TAG_LEN		16U
#define K230_SM4_IV_LEN			16U
#define K230_GCM_UPDATE_CHUNK_SIZE	0x10000U
#define K230_DOWNSTREAM_AES_KEY_SLOT	OTPKEY_3
#define K230_DOWNSTREAM_RSA_HASH_SLOT	OTPKEY_8
#define K230_DOWNSTREAM_SM4_KEY_SLOT	OTPKEY_5
#define K230_DOWNSTREAM_SM2_HASH_SLOT	OTPKEY_9

static struct tag_k230_ota g_boot_ota_tag;
static bool g_boot_ota_tag_valid;

unsigned long k230_get_encrypted_image_load_addr(void)
{
    unsigned long addr = g_dram_base + g_dram_size - ((g_dram_size / 3) * 2);
    return addr & ~(4096-1);
}

unsigned long k230_get_encrypted_image_decrypt_addr(void)
{
	unsigned long addr = g_dram_base + (g_dram_size / 2);

	return addr & ~(4096 - 1);
}

unsigned long k230_get_rttapp_load_addr(void)
{
    unsigned long addr = g_dram_base + g_dram_size - (g_dram_size / 3);
    return addr & ~(4096-1);
}

static bool k230_calc_range_end(ulong start, ulong size, ulong *end)
{
    ulong max_value = ~0UL;

    if (end == NULL)
        return false;

    if (size > (max_value - start))
        return false;

    *end = start + size;
    return true;
}

static bool k230_ranges_overlap(ulong start_a, ulong size_a,
                ulong start_b, ulong size_b)
{
    ulong end_a;
    ulong end_b;

    if ((size_a == 0) || (size_b == 0))
        return false;

    if (!k230_calc_range_end(start_a, size_a, &end_a) ||
        !k230_calc_range_end(start_b, size_b, &end_b))
        return true;

    return (start_a < end_b) && (start_b < end_a);
}

static ulong k230_get_encrypted_image_buffer_size(void)
{
    ulong load_addr = k230_get_encrypted_image_load_addr();
    ulong decrypt_addr = k230_get_encrypted_image_decrypt_addr();

    if (decrypt_addr <= load_addr)
        return 0;

    return decrypt_addr - load_addr;
}

static int k230_get_firmware_payload_limit(const char *toc_name,
                       uint64_t partition_size,
                       ulong *payload_limit)
{
    ulong buffer_size;

    if (payload_limit == NULL)
        return -1;

    buffer_size = k230_get_encrypted_image_buffer_size();
    if ((partition_size <= sizeof(firmware_head_s)) ||
        (buffer_size <= sizeof(firmware_head_s))) {
        printf("%s: invalid bounds for %s part=0x%llx buf=0x%lx\n",
               __func__, toc_name, partition_size, buffer_size);
        return -1;
    }

    *payload_limit = min_t(ulong,
                   (ulong)(partition_size - sizeof(firmware_head_s)),
                   buffer_size - sizeof(firmware_head_s));
    return 0;
}

static int k230_validate_image_layout(image_header_t *pUh, ulong src_data,
                      ulong src_len, ulong dst_len)
{
    ulong dram_end;
    ulong img_load_addr;
    ulong img_end_addr;

    if (pUh == NULL)
        return -1;

    img_load_addr = (ulong)image_get_load(pUh);

    if (!k230_calc_range_end(g_dram_base, g_dram_size, &dram_end) ||
        !k230_calc_range_end(img_load_addr, dst_len, &img_end_addr)) {
        printf("%s: address range overflow for %s\n", __func__, image_get_name(pUh));
        return -1;
    }

    if ((img_load_addr < g_dram_base) || (img_end_addr > dram_end)) {
        printf("%s: %s load range [0x%lx, 0x%lx) exceeds dram [0x%llx, 0x%lx)\n",
               __func__, image_get_name(pUh), img_load_addr, img_end_addr,
               g_dram_base, dram_end);
        return -1;
    }

    if ((image_get_comp(pUh) == IH_COMP_GZIP) &&
        k230_ranges_overlap(img_load_addr, dst_len, src_data, src_len)) {
        printf("%s: %s load range [0x%lx, 0x%lx) overlaps compressed source [0x%lx, 0x%lx)\n",
               __func__, image_get_name(pUh), img_load_addr, img_end_addr,
               src_data, src_data + src_len);
        return -1;
    }

    return 0;
}

static int k230_boot_decomp_to_load_addr(image_header_t* pUh, ulong des_len, ulong data, ulong* plen)
{
    int   ret               = 0;
    ulong img_load_addr     = (ulong)image_get_load(pUh);
    int   img_compress_algo = image_get_comp(pUh);

    // printf("image: %s load to 0x%lx, compress=%d src=0x%lx len=0x%lx\n", image_get_name(pUh), img_load_addr,
    //        img_compress_algo, data, *plen);

    if (IH_COMP_GZIP == img_compress_algo) {
        if (0x00 != (ret = gunzip((void*)img_load_addr, des_len, (void*)data, plen))) {
            printf("unzip fialed ret =%x\n", ret);
            return -1;
        }
    } else if (IH_COMP_NONE == img_compress_algo) {
        memmove((void*)img_load_addr, (void*)data, *plen);
    } else {
        printf("Error: Unsupport compress algo.\n");
        return -2;
    }

    flush_cache(img_load_addr, *plen);

    return ret;
}

static int k230_boot_check_and_get_plain_data(firmware_head_s *pfh,
                      const char *toc_name,
                      ulong *pplain_addr)
{
    pufs_dgst_st md;
    ulong plain_addr = 0;
    uint32_t outlen = 0;
    uint32_t otp_msc = 0;
    uint32_t otp_firmware_version = 0;
    uint32_t cur_firmware_version = 0;
    const uint8_t *cipher_data = (const uint8_t *)(pfh + 1);

    if (K230_IMAGE_MAGIC_NUM != pfh->magic) {
        printf("magic error 0x%08X != 0x%08X \n", K230_IMAGE_MAGIC_NUM, pfh->magic);
        return 1;
    }

    if (pufs_read_otp((uint8_t *)&otp_msc, OTP_BLOCK_PRODUCT_MISC_BYTES,
              OTP_BLOCK_PRODUCT_MISC_ADDR) != SUCCESS) {
        printf("otp product misc read error\n");
        return 5;
    }

    if ((otp_msc & K230_DISABLE_NONE_SECURITY_MASK) &&
        (pfh->crypto_type == NONE_SECURITY)) {
        printf("none security disabled by otp\n");
        return 6;
    }

    if (NONE_SECURITY == pfh->crypto_type) {
        if (SUCCESS != cb_pufs_hash(&md, cipher_data, pfh->length, SHA_256)) {
            printf("sha256 error\n");
            return 2;
        }

        if (memcmp(md.dgst, pfh->verify.none_sec.signature, SHA256_SUM_LEN)) {
            printf("sha256 error");
            return 2;
        }

        plain_addr = (ulong)cipher_data;
    } else if (INTERNATIONAL_SECURITY == pfh->crypto_type) {
        uint8_t puk_hash_otp[SHA256_SUM_LEN];
        const uint8_t *gcm_tag;
        const uint8_t *gcm_iv;
        uint32_t final_outlen = 0;
        uint32_t total_outlen = 0;
        uint32_t remaining_len;
        const uint8_t *gcm_input;
        uint8_t *gcm_output;

        if (pufs_read_otp(puk_hash_otp, sizeof(puk_hash_otp),
                  (K230_DOWNSTREAM_RSA_HASH_SLOT - OTPKEY_0) * OTP_KEY_LEN) != SUCCESS) {
            printf("otp rsa hash read error\n");
            return 7;
        }

        if (SUCCESS != cb_pufs_hash(&md, (const uint8_t *)&pfh->verify, 256 + 4, SHA_256)) {
            printf("rsa pubkey hash error\n");
            return 8;
        }

        if (memcmp(md.dgst, puk_hash_otp, sizeof(puk_hash_otp))) {
            printf("rsa pubkey hash mismatch\n");
            return 9;
        }

        if (pfh->length < (K230_GCM_IV_LEN + K230_GCM_TAG_LEN)) {
            printf("gcm payload too short\n");
            return 10;
        }

        gcm_iv = cipher_data;
        gcm_input = cipher_data + K230_GCM_IV_LEN;
        remaining_len = pfh->length - K230_GCM_IV_LEN - K230_GCM_TAG_LEN;
        gcm_tag = cipher_data + pfh->length - K230_GCM_TAG_LEN;
        if (cb_pufs_rsa_p1v15_verify(pfh->verify.rsa.signature,
                         RSA2048,
                         pfh->verify.rsa.n,
                         pfh->verify.rsa.e,
                         gcm_tag,
                         K230_GCM_TAG_LEN) != SUCCESS) {
            printf("rsa signature verify error\n");
            return 11;
        }

        plain_addr = k230_get_encrypted_image_decrypt_addr();
        if (cb_pufs_dec_gcm_init(AES, OTPKEY, K230_DOWNSTREAM_AES_KEY_SLOT,
                     256, gcm_iv, 12) != SUCCESS) {
            printf("gcm init error\n");
            return 12;
        }

        if (cb_pufs_dec_gcm_update(NULL, NULL, NULL, 0) != SUCCESS) {
            printf("gcm aad update error\n");
            return 12;
        }

        gcm_output = (uint8_t *)plain_addr;
        while (remaining_len > 0) {
            uint32_t chunk_len = remaining_len;

            if (chunk_len > K230_GCM_UPDATE_CHUNK_SIZE)
                chunk_len = K230_GCM_UPDATE_CHUNK_SIZE;

            if (cb_pufs_dec_gcm_update(gcm_output, &outlen,
                           gcm_input, chunk_len) != SUCCESS) {
                printf("gcm data update error off=0x%x len=0x%x\n",
                       total_outlen, chunk_len);
                return 12;
            }

            total_outlen += outlen;
            gcm_input += chunk_len;
            gcm_output += outlen;
            remaining_len -= chunk_len;
        }

        outlen = total_outlen;

        if (cb_pufs_dec_gcm_final(gcm_output, &final_outlen, gcm_tag,
                      K230_GCM_TAG_LEN) != SUCCESS) {
            printf("gcm final error\n");
            return 12;
        }

        outlen = total_outlen + final_outlen;
    } else if (CHINESE_SECURITY == pfh->crypto_type) {
        uint8_t puk_hash_otp[SHA256_SUM_LEN];
        pufs_ec_point_st puk = { .qlen = 32 };
        pufs_ecdsa_sig_st sig = { .qlen = 32 };
        const uint8_t *sm4_iv;
        const uint8_t *sm4_input;
        uint32_t sm4_input_len;

        if (pufs_read_otp(puk_hash_otp, sizeof(puk_hash_otp),
                  (K230_DOWNSTREAM_SM2_HASH_SLOT - OTPKEY_0) * OTP_KEY_LEN) != SUCCESS) {
            printf("otp sm2 hash read error\n");
            return 13;
        }

        if (SUCCESS != cb_pufs_hash(&md, (const uint8_t *)&pfh->verify,
                    sizeof(pfh->verify.sm2) - sizeof(pfh->verify.sm2.r) - sizeof(pfh->verify.sm2.s),
                    SM3)) {
            printf("sm2 pubkey hash error\n");
            return 14;
        }

        if (memcmp(md.dgst, puk_hash_otp, sizeof(puk_hash_otp))) {
            printf("sm2 pubkey hash mismatch\n");
            return 15;
        }

        memcpy(puk.x, pfh->verify.sm2.pukx, puk.qlen);
        memcpy(puk.y, pfh->verify.sm2.puky, puk.qlen);
        memcpy(sig.r, pfh->verify.sm2.r, sig.qlen);
        memcpy(sig.s, pfh->verify.sm2.s, sig.qlen);

        if (cb_pufs_sm2_verify(sig,
                      cipher_data,
                      pfh->length,
                      pfh->verify.sm2.id,
                      pfh->verify.sm2.idlen,
                      puk) != SUCCESS) {
            printf("sm2 signature verify error\n");
            return 16;
        }

        if (pfh->length < K230_SM4_IV_LEN) {
            printf("sm4 payload too short\n");
            return 17;
        }

        sm4_iv = cipher_data;
        sm4_input = cipher_data + K230_SM4_IV_LEN;
        sm4_input_len = pfh->length - K230_SM4_IV_LEN;

        plain_addr = k230_get_encrypted_image_decrypt_addr();
        if (cb_pufs_dec_cbc((uint8_t *)plain_addr, &outlen,
                    sm4_input, sm4_input_len,
                    SM4, OTPKEY, K230_DOWNSTREAM_SM4_KEY_SLOT, 128,
                    sm4_iv, 0) != SUCCESS) {
            printf("sm4 decrypt error\n");
            return 17;
        }
    } else {
        printf("error crypto type =0x%x\n", pfh->crypto_type);
        return 4;
    }

    if (pufs_read_otp((uint8_t *)&otp_firmware_version, OTP_BLOCK_VERSION_BYTES,
              OTP_BLOCK_VERSION_ADDR) != SUCCESS) {
        printf("otp version read error\n");
        return 18;
    }

    cur_firmware_version = *(uint32_t *)plain_addr;
    if (cur_firmware_version < otp_firmware_version) {
        printf("firmware rollback detected cur=0x%x otp=0x%x\n",
               cur_firmware_version, otp_firmware_version);
        return 19;
    }

    if (pplain_addr)
        *pplain_addr = plain_addr;

    return 0;
}

#if defined(CONFIG_MTD_SPI_NAND)

#define SPINAND_NAME "spi-nand0"

__weak ulong get_nand_start_by_boot_firmre_type(en_boot_sys_t sys)
{
    ulong blk_s = IMG_PART_NOT_EXIT;
    switch (sys) {
    case BOOT_SYS_RTT:
        blk_s = RTT_SYS_IN_SPI_NAND_OFF;
        break;
    case BOOT_SYS_UBOOT:
        blk_s = UBOOT_SYS_IN_SPI_NAND_OFF;
        break;
    default:
        break;
    }
    return blk_s;
}

static struct mtd_info* get_mtd_by_name(const char* name)
{
    struct mtd_info* mtd;

    mtd_probe_devices();

    mtd = get_mtd_device_nm(name);
    if (IS_ERR_OR_NULL(mtd)) {
        printf("MTD device %s not found, ret %ld\n", name, PTR_ERR(mtd));
    }

    return mtd;
}

static inline bool mtd_is_aligned_with_block_size(struct mtd_info* mtd, u64 size)
{
    return !do_div(size, mtd->erasesize);
}

#endif

#if defined(CONFIG_MMC)
static fdt_addr_t k230_get_boot_mmc_addr(void)
{
    switch (g_boot_medium) {
    case BOOT_MEDIUM_SDIO0:
        return 0x91580000;
    case BOOT_MEDIUM_SDIO1:
        return 0x91581000;
    default:
        return FDT_ADDR_T_NONE;
    }
}

static int k230_mmc_init(void)
{
    int ret = 0;

    if (!pblk_desc) {
        struct udevice* dev = NULL;
        struct mmc*     mmc = NULL;

        fdt_addr_t boot_mmc_addr = k230_get_boot_mmc_addr();

        if (boot_mmc_addr == FDT_ADDR_T_NONE) {
            ret = -1;
            goto out;
        }

        for (uclass_first_device(UCLASS_MMC, &dev); dev; uclass_next_device(&dev)) {
            if (dev_read_addr(dev) != boot_mmc_addr) {
                continue;
            }

            mmc = mmc_get_mmc_dev(dev);
            break;
        }

        if (NULL == mmc) {
            ret = -2;
            goto out;
        }

        mmc->user_speed_mode = MMC_MODES_END;

        if (mmc_init(mmc)) {
            ret = -3;
            goto out;
        }

        pblk_desc = mmc_get_blk_desc(mmc);
        if (NULL == pblk_desc) {
            ret = -4;
            goto out;
        }
    }

out:
    return ret;
}
#endif

#if defined(CONFIG_MMC)
/* Read exactly len bytes from a block-aligned offset. A partial last block
 * goes through a bounce buffer so nothing past len is written. */
static int k230_read_mmc(uint64_t offset, size_t len, void *buf)
{
    static u8 tail[BLKSZ] __aligned(ARCH_DMA_MINALIGN);
    lbaint_t start, full;
    size_t rest;

    if (!pblk_desc)
        return -ENODEV;
    if (pblk_desc->blksz != BLKSZ || offset % BLKSZ) {
        printf("%s: unaligned read: off=0x%llx blksz=%lu\n",
               __func__, offset, pblk_desc->blksz);
        return -EINVAL;
    }

    start = offset / BLKSZ;
    full = len / BLKSZ;
    rest = len % BLKSZ;
    if (start > pblk_desc->lba ||
        full + (rest ? 1 : 0) > pblk_desc->lba - start) {
        printf("%s: read outside MMC: off=0x%llx len=0x%lx\n",
               __func__, offset, (ulong)len);
        return -EINVAL;
    }

    if (full && blk_dread(pblk_desc, start, full, buf) != full)
        return -EIO;
    if (rest) {
        if (blk_dread(pblk_desc, start + full, 1, tail) != 1)
            return -EIO;
        memcpy((u8 *)buf + full * BLKSZ, tail, rest);
    }

    return 0;
}
#endif

#if defined(CONFIG_SPI_FLASH) && (!defined(CONFIG_SPL_BUILD) || defined(CONFIG_SPL_SPI_FLASH_SUPPORT))
static struct spi_flash *k230_get_spi_nor(void)
{
    static struct spi_flash *flash;

    if (!flash) {
#if CONFIG_IS_ENABLED(DM_SPI_FLASH)
        struct udevice *dev;
        int ret;

        /* Keep the DT clock and bus widths. The legacy probe API overrides
         * the hardware with SF_DEFAULT_SPEED without updating the bus cache. */
        ret = spi_flash_probe_bus_cs(CONFIG_SF_DEFAULT_BUS,
                        CONFIG_SF_DEFAULT_CS, &dev);
        if (ret) {
            printf("%s: SPI NOR probe failed: %d\n", __func__, ret);
            return NULL;
        }
        flash = dev_get_uclass_priv(dev);
#else
        flash = spi_flash_probe(CONFIG_SF_DEFAULT_BUS, CONFIG_SF_DEFAULT_CS,
                    CONFIG_SF_DEFAULT_SPEED, CONFIG_SF_DEFAULT_MODE);
#endif
        if (!flash) {
            printf("%s: SPI NOR probe failed\n", __func__);
            return NULL;
        }
    }

    return flash;
}

static int k230_read_spi_nor(uint64_t offset, uint64_t limit, size_t len, void *buf)
{
    struct spi_flash *flash = k230_get_spi_nor();

    if (!flash)
        return -ENODEV;

    if (limit > flash->size)
        limit = flash->size;
    /* Check before narrowing the TOC's 64-bit offset to the SPI API's u32. */
    if (offset > limit || len > limit - offset) {
        printf("%s: read outside SPI NOR: off=0x%llx len=0x%lx\n",
               __func__, offset, (ulong)len);
        return -EINVAL;
    }

    return spi_flash_read(flash, (u32)offset, len, buf);
}

static int k230_write_spi_nor(uint64_t offset, uint64_t limit, size_t len, const void *buf)
{
    struct spi_flash *flash = k230_get_spi_nor();
    size_t erase_len;
    int ret;

    if (!flash || !flash->sector_size)
        return -ENODEV;

    if (limit > flash->size)
        limit = flash->size;
    if (offset % flash->sector_size) {
        printf("%s: unaligned NOR write off=0x%llx sector=0x%x\n",
               __func__, offset, flash->sector_size);
        return -EINVAL;
    }
    erase_len = roundup(len, flash->sector_size);
    if (offset > limit || erase_len > limit - offset) {
        printf("%s: NOR write out of bounds: off=0x%llx erase=0x%lx limit=0x%llx\n",
               __func__, offset, (ulong)erase_len, limit);
        return -EINVAL;
    }

    ret = spi_flash_erase(flash, (u32)offset, erase_len);
    if (ret) {
        printf("%s: NOR erase failed at 0x%llx: %d\n", __func__, offset, ret);
        return ret;
    }

    ret = spi_flash_write(flash, (u32)offset, len, buf);
    if (ret) {
        printf("%s: NOR write failed at 0x%llx: %d\n", __func__, offset, ret);
        return ret;
    }

    return 0;
}
#endif

#if defined(CONFIG_MTD_SPI_NAND)
#define K230_NAND_MARKER_READ_TRIES 3

/*
 * Bad-block marker of the block at blk as every boot and the kernel OTA
 * backend see it: OOB bytes 0 and 1 of its first page, read raw. Returns 1 if
 * bad, 0 if good, <0 if it stays unreadable after K230_NAND_MARKER_READ_TRIES
 * reads. An unreadable marker is an error, never "bad": skipping a good block
 * would shift the block mapping of the whole region. Unlike mtd_block_isbad()
 * this also ignores the RAM BBT, which marks a block worn even when its marker
 * could not be written.
 */
static int k230_spi_nand_marker_bad(struct mtd_info *mtd, uint64_t blk)
{
    int ret = -EIO;

    for (int i = 0; i < K230_NAND_MARKER_READ_TRIES; i++) {
        u8 marker[2] = { 0, 0 };
        struct mtd_oob_ops op = {};

        op.mode = MTD_OPS_RAW;
        op.oobbuf = marker;
        op.ooblen = sizeof(marker);
        op.ooboffs = 0;
        ret = mtd_read_oob(mtd, blk, &op);
        if (!ret && op.oobretlen == sizeof(marker))
            return (marker[0] != 0xFF || marker[1] != 0xFF) ? 1 : 0;
        if (!ret)
            ret = -EIO;
    }

    return ret;
}

/* Read exactly len bytes of data stored from a page-aligned offset, skipping
 * bad blocks, without reading at or beyond limit. Corrected bitflips are not
 * errors. */
static int k230_read_spi_nand(uint64_t offset, uint64_t limit, size_t len, void *buf)
{
    struct mtd_info *mtd = get_mtd_by_name(SPINAND_NAME);
    struct mtd_oob_ops op = {};
    u8 *dst = buf;
    int ret = 0;

    if (IS_ERR_OR_NULL(mtd))
        return -ENODEV;
    if (limit > mtd->size)
        limit = mtd->size;
    if (offset % mtd->writesize) {
        printf("%s: unaligned read: off=0x%llx page=0x%x\n",
               __func__, offset, mtd->writesize);
        ret = -EINVAL;
        goto out;
    }

    op.mode = MTD_OPS_AUTO_OOB;
    while (len) {
        if (offset >= limit) {
            printf("%s: read reached partition end at 0x%llx\n", __func__, offset);
            ret = -EINVAL;
            goto out;
        }
        if (mtd_is_aligned_with_block_size(mtd, offset)) {
            int bad = k230_spi_nand_marker_bad(mtd, offset);

            /* Fail this read (the caller falls back) rather than guess */
            if (bad < 0) {
                printf("%s: bad-block marker unreadable at 0x%llx (%d)\n",
                       __func__, offset, bad);
                ret = bad;
                goto out;
            }
            if (bad) {
                offset += mtd->erasesize;
                continue;
            }
        }

        op.datbuf = dst;
        op.len = min_t(size_t, len, mtd->writesize);
        op.retlen = 0;
        ret = mtd_read_oob(mtd, offset, &op);
        if (ret && !mtd_is_bitflip(ret)) {
            printf("%s: read error at 0x%llx: %d\n", __func__, offset, ret);
            goto out;
        }
        if (op.retlen != op.len) {
            ret = -EIO;
            goto out;
        }
        ret = 0;
        offset += mtd->writesize;
        dst += op.len;
        len -= op.len;
    }

out:
    put_mtd_device(mtd);
    return ret;
}

/*
 * Mark a block bad after a failed erase or program. Its data may only move to
 * the next good block once the marker reads bad: every later boot (and the
 * kernel) maps the region by the marker alone.
 */
static int k230_spi_nand_retire(struct mtd_info *mtd, uint64_t blk)
{
    int ret = mtd_block_markbad(mtd, blk);

    if (k230_spi_nand_marker_bad(mtd, blk) == 1)
        return 0;

    printf("%s: could not mark NAND block 0x%llx bad (%d), not remapping it\n",
           __func__, blk, ret);
    return -EIO;
}

/*
 * Erase and program len bytes from an erase-block-aligned offset, skipping
 * bad blocks, without crossing limit. A block whose erase or program fails is
 * retired and everything it was to hold is written to the next good block,
 * as the kernel OTA NAND backend does.
 */
static int k230_write_spi_nand(uint64_t offset, uint64_t limit, size_t len, const void *buf)
{
    static u8 page_buf[4096] __aligned(ARCH_DMA_MINALIGN);
    struct mtd_info *mtd = get_mtd_by_name(SPINAND_NAME);
    const u8 *src = buf;
    int ret = 0;

    if (IS_ERR_OR_NULL(mtd))
        return -ENODEV;
    if (limit > mtd->size)
        limit = mtd->size;
    if (!mtd->writesize || mtd->writesize > sizeof(page_buf) ||
        !mtd_is_aligned_with_block_size(mtd, offset)) {
        printf("%s: invalid NAND write off=0x%llx page=0x%x blk=0x%x\n",
               __func__, offset, mtd->writesize, mtd->erasesize);
        ret = -EINVAL;
        goto out;
    }

    while (len) {
        struct erase_info ei;
        const u8 *blk_src;
        size_t blk_len, blk_left;
        uint64_t blk;
        bool failed = false;
        int bad = 0;

        /* Skip by the on-flash marker, as later boots will */
        while (offset < limit && (bad = k230_spi_nand_marker_bad(mtd, offset)) == 1)
            offset += mtd->erasesize;
        if (bad < 0) {
            printf("%s: bad-block marker read failed at 0x%llx (%d)\n",
                   __func__, offset, bad);
            ret = bad;
            goto out;
        }
        if (offset >= limit || mtd->erasesize > limit - offset) {
            printf("%s: NAND write reached partition end at 0x%llx\n", __func__, offset);
            ret = -ENOSPC;
            goto out;
        }

        memset(&ei, 0, sizeof(ei));
        ei.mtd = mtd;
        ei.addr = offset;
        ei.len = mtd->erasesize;
        ret = mtd_erase(mtd, &ei);
        if (ret) {
            printf("%s: NAND erase failed at 0x%llx (%d), marking bad\n",
                   __func__, offset, ret);
            if (k230_spi_nand_retire(mtd, offset)) {
                ret = -EIO;
                goto out;
            }
            offset += mtd->erasesize;
            continue;
        }

        blk = offset;
        blk_src = src;
        blk_len = len;
        blk_left = mtd->erasesize;
        while (len && blk_left) {
            struct mtd_oob_ops op = {};
            size_t chunk = min_t(size_t, len, mtd->writesize);

            memset(page_buf, 0xFF, mtd->writesize);
            memcpy(page_buf, src, chunk);

            op.mode = MTD_OPS_AUTO_OOB;
            op.datbuf = page_buf;
            op.len = mtd->writesize;
            ret = mtd_write_oob(mtd, offset, &op);
            if (ret || op.retlen != mtd->writesize) {
                printf("%s: NAND program failed at 0x%llx (%d), marking block bad\n",
                       __func__, offset, ret);
                failed = true;
                break;
            }

            offset += mtd->writesize;
            src += chunk;
            len -= chunk;
            blk_left -= mtd->writesize;
        }

        if (failed) {
            if (k230_spi_nand_retire(mtd, blk)) {
                ret = -EIO;
                goto out;
            }
            /* Start this block's share over in the next good block */
            offset = blk + mtd->erasesize;
            src = blk_src;
            len = blk_len;
            ret = 0;
        }
    }

out:
    put_mtd_device(mtd);
    return ret;
}
#endif

/* Read len bytes at offset from the boot medium without crossing limit,
 * the end of the region being read. */
static int k230_read_medium(uint64_t offset, uint64_t limit, size_t len, void *buf)
{
    if (offset > limit || len > limit - offset) {
        printf("%s: read outside region: off=0x%llx len=0x%lx end=0x%llx\n",
               __func__, offset, (ulong)len, limit);
        return -EINVAL;
    }

#if defined(CONFIG_MMC)
    if ((BOOT_MEDIUM_SDIO0 == g_boot_medium) || (BOOT_MEDIUM_SDIO1 == g_boot_medium))
        return k230_read_mmc(offset, len, buf);
#endif
#if defined(CONFIG_SPI_FLASH) && (!defined(CONFIG_SPL_BUILD) || defined(CONFIG_SPL_SPI_FLASH_SUPPORT))
    if (g_boot_medium == BOOT_MEDIUM_NORFLASH)
        return k230_read_spi_nor(offset, limit, len, buf);
#endif
#if defined(CONFIG_MTD_SPI_NAND)
    if (g_boot_medium == BOOT_MEDIUM_NANDFLASH)
        return k230_read_spi_nand(offset, limit, len, buf);
#endif

    printf("%s: Error, unsupport media type %d\n", __func__, g_boot_medium);
    return -ENODEV;
}

static void *k230_read_toc(void)
{
    int ret = 0;
    void *toc_buf;

    memset(&toc, 0, sizeof(toc));

    if (K230_TOC_ENTRY_SIZE != sizeof(struct k230_toc_entry)) {
        printf("%s: struct k230_toc_entry(%lu) must aligned to 64B\n",
               __func__, sizeof(struct k230_toc_entry));
        ret = -1;
        goto out;
    }
    toc_buf = (void *)k230_get_encrypted_image_load_addr();

#if defined(CONFIG_MMC)
    if ((BOOT_MEDIUM_SDIO0 == g_boot_medium) || (BOOT_MEDIUM_SDIO1 == g_boot_medium)) {
        ret = k230_mmc_init();
        if (0 != ret) {
            printf("%s: k230_mmc_init fail: %d\n", __func__, ret);
            goto out;
        }
    }
#endif

    ret = k230_read_medium(K230_TOC_OFFSET, ~0ULL,
                   K230_TOC_MAX_ENTRIES * K230_TOC_ENTRY_SIZE, toc_buf);
    if (ret)
        printf("%s: failed to read TOC: %d\n", __func__, ret);

out:
    if (0 != ret) {
        return NULL;
    }

    return toc_buf;
}

#if 0
static void dump_toc_info(void)
{
    printf("\n");
    printf("=============== K230 TOC (Table of Contents) ===============\n");
    printf("TOC Location: 0x%08x (sector %u)\n", K230_TOC_OFFSET, K230_TOC_SECTOR);
    printf("Total Entries: %u\n", toc.entry_count);
    printf("------------------------------------------------------------\n");
    printf("%-16s %-12s %-12s %-6s %-6s\n",
           "Name", "Offset", "Size", "Load", "Boot");
    printf("------------------------------------------------------------\n");

    for (int i = 0; i < toc.entry_count; i++) {
        struct k230_toc_entry *entry = &toc.entries[i];

        printf("%-16s  0x%08lx    0x%08lx %-6s   0x%x\n",
               entry->name,
               entry->offset,
               entry->size,
               entry->load ? "YES" : "NO",
               entry->boot);
    }

    printf("============================================================\n");
    printf("\n");
}
#endif

static int k230_parse_toc(void *toc_buf)
{
    struct k230_toc_entry *src = toc_buf;

	toc.entry_count = 0;
	for (int i = 0; i < K230_TOC_MAX_ENTRIES; i++) {
        struct k230_toc_entry *dst = &toc.entries[toc.entry_count];

        /* SPI flash keeps unwritten TOC slots erased as 0xff. */
        if ((src->name[0] == '\0') || ((u8)src->name[0] == 0xff)) {
			break;
		}

		memcpy(dst, src, sizeof(struct k230_toc_entry));

		toc.entry_count++;
        src ++;
	}

#if 0
    dump_toc_info();
#endif

	return (toc.entry_count > 0) ? 0 : -7;
}

static int k230_write_medium(uint64_t offset, uint64_t limit, size_t len, const void *buf)
{
    if (offset > limit || len > limit - offset)
        return -EINVAL;

#if defined(CONFIG_MMC) && CONFIG_IS_ENABLED(MMC_WRITE)
    if ((BOOT_MEDIUM_SDIO0 == g_boot_medium) ||
        (BOOT_MEDIUM_SDIO1 == g_boot_medium)) {
        lbaint_t start, blocks;

        if (!pblk_desc || pblk_desc->blksz != BLKSZ || (offset % BLKSZ) || (len % BLKSZ))
            return -EINVAL;

        start = offset / BLKSZ;
        blocks = len / BLKSZ;
        if (start > pblk_desc->lba || blocks > pblk_desc->lba - start)
            return -EINVAL;

        if (blk_dwrite(pblk_desc, start, blocks, buf) != blocks)
            return -EIO;
        return 0;
    }
#endif
#if defined(CONFIG_SPI_FLASH) && (!defined(CONFIG_SPL_BUILD) || defined(CONFIG_SPL_SPI_FLASH_SUPPORT))
    if (g_boot_medium == BOOT_MEDIUM_NORFLASH)
        return k230_write_spi_nor(offset, limit, len, buf);
#endif
#if defined(CONFIG_MTD_SPI_NAND)
    if (g_boot_medium == BOOT_MEDIUM_NANDFLASH)
        return k230_write_spi_nand(offset, limit, len, buf);
#endif

    return -ENOSYS;
}

static void k230_fill_ota_storage_ops(struct k230_ota_storage_ops *ops)
{
    memset(ops, 0, sizeof(*ops));
    ops->read = k230_read_medium;
    ops->write = k230_write_medium;

    for (int i = 0; i < toc.entry_count; i++) {
        struct k230_toc_entry *e = &toc.entries[i];

        if (!strncmp(e->name, "ota_meta", sizeof(e->name))) {
            uint64_t half = e->size / 2;
            uint64_t align = BLKSZ;

#if defined(CONFIG_SPI_FLASH) && (!defined(CONFIG_SPL_BUILD) || defined(CONFIG_SPL_SPI_FLASH_SUPPORT))
            if (g_boot_medium == BOOT_MEDIUM_NORFLASH) {
                struct spi_flash *flash = k230_get_spi_nor();
                align = flash ? flash->sector_size : 0;
            }
#endif
#if defined(CONFIG_MTD_SPI_NAND)
            if (g_boot_medium == BOOT_MEDIUM_NANDFLASH) {
                struct mtd_info *mtd = get_mtd_by_name(SPINAND_NAME);
                align = IS_ERR_OR_NULL(mtd) ? 0 : mtd->erasesize;
            }
#endif
            if (align && e->size >= 2 * align && !(e->offset % align) &&
                !(half % align) && !(e->size % (2 * align))) {
                ops->meta_base = e->offset;
                ops->meta_half_size = half;
            } else {
                printf("K230 boot: ota_meta size/offset invalid for medium (off=0x%llx size=0x%llx align=0x%llx); booting read-only defaults\n",
                       e->offset, e->size, align);
            }
            break;
        }
    }
}

static uint get_gunzip_dest_length(const u8 *zipped_data, uint zipped_len)
{
    if (zipped_data == NULL || zipped_len < 4) {
        return 0;
    }
    
    uint original_len;
    memcpy(&original_len, zipped_data + zipped_len - 4, 4);
    
    return original_len;
}

static uint _k230_load_img(const char *toc_name, uint64_t offset,
               uint64_t partition_size)
{
    int ret = 0;
    ulong src_len, src_data, dst_len, plain_addr = 0;
    ulong max_payload_len = 0;
    uint64_t limit;
    image_header_t *pUh = NULL;
    ulong buff = k230_get_encrypted_image_load_addr();
    firmware_head_s *pfh = (firmware_head_s*)buff;
    bool is_rtapp = false;

    ret = k230_get_firmware_payload_limit(toc_name, partition_size,
                          &max_payload_len);
    if (ret) {
        ret = -1;
        goto out;
    }

    if (IMG_PART_NOT_EXIT == offset || partition_size > ~0ULL - offset) {
        printf("%s: invalid partition for %s: off=0x%llx size=0x%llx\n",
               __func__, toc_name, offset, partition_size);
        ret = -1;
        goto out;
    }
    limit = offset + partition_size;

    ret = k230_read_medium(offset, limit, sizeof(*pfh), (void *)buff);
    if (ret) {
        printf("%s: read firmware header of %s failed: %d\n", __func__, toc_name, ret);
        goto out;
    }

    if (pfh->magic != K230_IMAGE_MAGIC_NUM) {
        printf("%s: %s magic 0x%x != 0x%x off=0x%llx\n",
               __func__, toc_name, pfh->magic, K230_IMAGE_MAGIC_NUM, offset);
        ret = -1;
        goto out;
    }

    if (pfh->length > max_payload_len) {
        printf("%s: %s payload 0x%x exceeds limit 0x%lx (part=0x%llx)\n",
               __func__, toc_name, pfh->length, max_payload_len,
               partition_size);
        ret = -1;
        goto out;
    }

    /* Re-read from the image start so the read stays aligned on every medium. */
    ret = k230_read_medium(offset, limit, sizeof(*pfh) + pfh->length, (void *)buff);
    if (ret) {
        printf("%s: read firmware %s failed: %d\n", __func__, toc_name, ret);
        goto out;
    }

    ret = k230_boot_check_and_get_plain_data((firmware_head_s*)buff, toc_name, &plain_addr);
    if (ret) {
        printf("%s: decrypt image failed: %d\n", __func__, ret);
        ret = -1;
        goto out;
    }

    pUh = (image_header_t*)(plain_addr + 4);
    if (!image_check_magic(pUh)) {
        printf("%s: bad magic\n", __func__);
        ret = -1;
        goto out;
    }

    src_len  = image_get_size(pUh);
    src_data = image_get_data(pUh);

    if (IH_TYPE_MULTI == image_get_type(pUh)) {
        image_multi_getimg(pUh, 0, &src_data, &src_len);
    }

    if (image_get_comp(pUh) == IH_COMP_GZIP) {
        dst_len = get_gunzip_dest_length((u8 *)src_data, src_len);
        if (0 == dst_len) {
            dst_len = 0x6000000;
        }
    } else {
        dst_len = src_len;
    }

    is_rtapp = (strncmp(image_get_name(pUh), "rtapp", 32) == 0);
    if (is_rtapp) {
        rtapp_size = dst_len;
        rtapp_load_addr = k230_get_rttapp_load_addr();
        image_set_load(pUh, rtapp_load_addr);
    }

    ret = k230_validate_image_layout(pUh, src_data, src_len, dst_len);
    if (ret) {
        printf("%s: invalid image layout for %s\n", __func__, image_get_name(pUh));
        ret = -1;
        goto out;
    }

    if (is_rtapp) {
        rttapp_loaded = 1;
    }

    ret = k230_boot_decomp_to_load_addr(pUh, dst_len, src_data, &src_len);
    if (ret) {
        printf("%s: decomp_to_load_addr fail: %d\n", __func__, ret);
        ret = -1;
    }

out:
    if (0 != ret) {
        return INVALID_LOAD_ADDR;
    }

    return image_get_load(pUh);
}

struct k230_loaded_slot {
    int core0_idx;
    int core1_idx;
    uint32_t core0_addr;
    uint32_t core1_addr;
    uint64_t rtapp_addr;
    uint64_t rtapp_size;
    uint64_t rtapp_loaded;
};

static int k230_load_slot_images(uint8_t slot_idx, struct k230_loaded_slot *out)
{
    char slot = (slot_idx == 1) ? 'B' : 'A';
    uint l_addr;

    memset(out, 0, sizeof(*out));
    out->core0_idx = -1;
    out->core1_idx = -1;

    /* Reset global rtapp state before attempting this slot */
    rtapp_load_addr = 0;
    rtapp_size = 0;
    rttapp_loaded = 0;

    for (int i = 0; i < toc.entry_count; i++) {
        struct k230_toc_entry *e = &toc.entries[i];

        if (!e->load)
            continue;

        if (0 == strncmp(e->name, "rtt_a", sizeof(e->name)) ||
            0 == strncmp(e->name, "rtapp_a", sizeof(e->name))) {
            if (slot == 'B')
                continue;
        } else if (0 == strncmp(e->name, "rtt_b", sizeof(e->name)) ||
                   0 == strncmp(e->name, "rtapp_b", sizeof(e->name))) {
            if (slot == 'A')
                continue;
        }

        l_addr = _k230_load_img(e->name, e->offset, e->size);
        if (l_addr == INVALID_LOAD_ADDR) {
            printf("%s: load %s failed on slot %c\n", __func__, e->name, slot);
            return -1;
        }

        if (e->boot & K230_BOOT_FLAG_MASK) {
            int core_num = (e->boot & K230_BOOT_CORE_MASK) >> K230_BOOT_CORE_SHIFT;

            if (core_num == 0) {
                out->core0_idx = i;
                out->core0_addr = l_addr;
            } else if (core_num == 1) {
                out->core1_idx = i;
                out->core1_addr = l_addr;
            }
        }
    }

    if (out->core0_idx < 0 && out->core1_idx < 0) {
        printf("%s: no bootable image found for slot %c\n", __func__, slot);
        return -1;
    }

    out->rtapp_addr = rtapp_load_addr;
    out->rtapp_size = rtapp_size;
    out->rtapp_loaded = rttapp_loaded;
    return 0;
}

static void k230_commit_loaded_slot(const struct k230_loaded_slot *loaded)
{
    /* Commit loaded slot boot entries cleanly without stale flags */
    for (int i = 0; i < toc.entry_count; i++)
        toc.entries[i].boot &= ~K230_BOOT_FLAG_MASK;

    if (loaded->core0_idx >= 0) {
        toc.entries[loaded->core0_idx].load_addr = loaded->core0_addr;
        toc.entries[loaded->core0_idx].boot |= K230_BOOT_FLAG_MASK;
    }
    if (loaded->core1_idx >= 0) {
        toc.entries[loaded->core1_idx].load_addr = loaded->core1_addr;
        toc.entries[loaded->core1_idx].boot |= K230_BOOT_FLAG_MASK;
    }
    rtapp_load_addr = loaded->rtapp_addr;
    rtapp_size = loaded->rtapp_size;
    rttapp_loaded = loaded->rtapp_loaded;
}

static int k230_load_img(void)
{
    struct k230_ota_storage_ops ota_ops;
    struct k230_ota_ctx ota_ctx;
    struct k230_loaded_slot loaded;
    unsigned int tried = 0;
    int unrecorded = -1; /* trial slot that loaded but whose attempt was not recorded */
    int first;
    uint8_t cand;

    g_boot_ota_tag_valid = false;
    memset(&g_boot_ota_tag, 0, sizeof(g_boot_ota_tag));

    k230_fill_ota_storage_ops(&ota_ops);
    k230_ota_init(&ota_ctx, &ota_ops);
    first = k230_ota_select_initial_slot(&ota_ctx);
    if (first < 0) {
        k230_ota_flush_on_abort(&ota_ctx);
        return -1;
    }
    cand = (uint8_t)first;

    for (;;) {
        tried |= 1u << cand;

        if (k230_load_slot_images(cand, &loaded) == 0) {
            uint8_t peer = cand ^ 1u;
            bool arm_wdt = false;

            if ((int)cand == unrecorded) {
                printf("K230 boot: booting slot %c without WDT0 (trial not recorded)\n",
                       cand ? 'B' : 'A');
            } else if (k230_ota_prepare_boot(&ota_ctx, cand, &arm_wdt) != 0) {
                /*
                 * The trial attempt could not be recorded, so a hang in this
                 * slot would reboot into it forever. Prefer a bootable peer;
                 * otherwise boot it once without the watchdog.
                 */
                if (!(tried & (1u << peer)) && k230_ota_slot_bootable(&ota_ctx, peer)) {
                    printf("K230 boot: cannot record trial of slot %c, booting %c\n",
                           cand ? 'B' : 'A', peer ? 'B' : 'A');
                    ota_ctx.boot_reason = OTA_BOOT_REASON_FALLBACK_LOAD_ERR;
                    unrecorded = cand;
                    cand = peer;
                    continue;
                }
                printf("K230 boot: cannot record trial of slot %c, booting it without WDT0\n",
                       cand ? 'B' : 'A');
                arm_wdt = false;
            }

            k230_commit_loaded_slot(&loaded);
            k230_ota_finish_boot(&ota_ctx, cand, arm_wdt, &g_boot_ota_tag);
            g_boot_ota_tag_valid = true;
            return 0;
        }

        {
            int next = k230_ota_on_load_failed(&ota_ctx, cand);

            if (next >= 0 && next == unrecorded) {
                cand = (uint8_t)next; /* peer failed too: fall back to the loadable trial slot */
                continue;
            }
            if (next < 0 || (tried & (1u << next)))
                break;
            cand = (uint8_t)next;
        }
    }

    k230_ota_flush_on_abort(&ota_ctx);
    return -1;
}

static void k230_boot_core(int core, ulong run_addr)
{
    switch (core) {
    case 0: {
        void (*run)(ulong hart, void* dtb);

        icache_disable();
        dcache_disable();

        asm volatile(".long 0x0170000b\n" ::: "memory");
        run = (void (*)(ulong, void*))run_addr;
        run(0, 0);

        break;
    }
    case 1: {

        writel(run_addr, (void*)0x91102104ULL);
        writel(0x10001000, (void*)0x9110100cULL);
        writel(0x10001, (void*)0x9110100cULL);
        writel(0x10000, (void*)0x9110100cULL);

        break;
    }
    default:
        printf("invalid core num boot to\n");
        break;
    }

}

static void k230_setup_user_tag(void)
{
    setup_start_tag();
    setup_k230_ddr_size_tag(g_dram_size);
    if(rttapp_loaded) {
        setup_k230_rtapp_tag(rtapp_size, rtapp_load_addr);
    }
    if (g_boot_ota_tag_valid) {
        setup_k230_ota_tag(&g_boot_ota_tag);
    }
    setup_end_tag();
}

static void k230_boot_img(void)
{
    struct k230_toc_entry *core0_entry = NULL;
    struct k230_toc_entry *core1_entry = NULL;

    for (int i = 0; i < toc.entry_count; i++) {
        struct k230_toc_entry *e = &toc.entries[i];

        if (e->boot & K230_BOOT_FLAG_MASK) {
            int core_num = (e->boot & K230_BOOT_CORE_MASK) >> K230_BOOT_CORE_SHIFT;

            if (core_num == 0) {
                core0_entry = e;
            } else if (core_num == 1) {
                core1_entry = e;
            }
        }
    }

    if (core1_entry) {
        k230_setup_user_tag();
        k230_boot_core(1, core1_entry->load_addr);
    }

    if (core0_entry) {
        k230_boot_core(0, core0_entry->load_addr);
    }

    while (1) {
        asm volatile("wfi");
    }
}

int k230_run_system(void)
{
    int ret = 0;
    void *toc_buf;

    toc_buf = k230_read_toc();
    if (NULL == toc_buf) {
        printf("%s: k230_read_toc fail\n", __func__);
        ret = -1;
        goto out;
    }

    ret = k230_parse_toc(toc_buf);
    if (0 != ret) {
        printf("%s: not toc exit: %d\n", __func__, ret);
        goto out;
    }

    ret = k230_load_img();
    if (0 != ret) {
        printf("%s: k230_load_img fail: %d\n", __func__, ret);
        goto out;
    }

    k230_boot_img();

out:
    return ret;
}
