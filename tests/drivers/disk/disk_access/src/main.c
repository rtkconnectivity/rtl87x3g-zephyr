/*
 * Copyright (c) 2021 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * WARNING: This test will overwrite data on any disk utilized. Do not run
 * this test with an disk that has useful data
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/device.h>

#if defined(CONFIG_SOC_SERIES_RTL87X3G)
#include <wdg.h>
#endif

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
#include <ff.h>
#include <zephyr/fs/fs.h>
#include <zephyr/drivers/loopback_disk.h>
#endif

#ifdef CONFIG_DISK_ACCESS_TEST_FS_FORMAT
#include <ff.h>
#include <zephyr/fs/fs.h>
#endif

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
#include <zephyr/drivers/sdhc.h>
#include <zephyr/sys/atomic.h>
#endif

#if defined(CONFIG_DISK_DRIVER_SDMMC)
#define DISK_NAME_PHYS CONFIG_SDMMC_VOLUME_NAME
#elif defined(CONFIG_DISK_DRIVER_MMC)
#define DISK_NAME_PHYS CONFIG_MMC_VOLUME_NAME
#elif defined(CONFIG_DISK_DRIVER_FLASH)
#define DISK_NAME_PHYS "NAND"
#elif defined(CONFIG_NVME)
#define DISK_NAME_PHYS "nvme0n0"
#elif defined(CONFIG_DISK_DRIVER_RAM)
/* Since ramdisk is enabled by default on e.g. qemu boards, it needs to be checked last to not
 * override other backends.
 */
#define DISK_NAME_PHYS "RAM"
#else
#error "No disk device defined, is your board supported?"
#endif

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
#define DISK_NAME "loopback0"
#else
#define DISK_NAME DISK_NAME_PHYS
#endif

/* Assume the largest sector we will encounter is 512 bytes */
#define SECTOR_SIZE 512

/* Sector counts to read */
#define SECTOR_COUNT1 8
#define SECTOR_COUNT2 1
#define SECTOR_COUNT3 13
#define SECTOR_COUNT4 15

#define OVERFLOW_CANARY 0xDE

static const char *disk_pdrv = DISK_NAME;
static uint32_t disk_sector_count;
static uint32_t disk_sector_size;

#if defined(CONFIG_SOC_SERIES_RTL87X3G)
/* Row length padded to a 32-byte cache line and the whole buffer 32-byte
 * aligned so both rows satisfy CONFIG_SDHC_BUFFER_ALIGNMENT (and are DMA
 * cache-line aligned). Unaligned buffers make the SD stack bounce through the
 * 512-byte per-card buffer one block at a time (CMD24/CMD17); aligned buffers
 * let it issue real multi-block CMD25/CMD18. +4 keeps room past the last sector
 * for the overflow canary.
 */
#define SCRATCH_ROW_LEN ROUND_UP(SECTOR_COUNT4 * SECTOR_SIZE + 4, 32)
static uint8_t scratch_buf[2][SCRATCH_ROW_LEN] __aligned(32);
#else
/* + 4 to make sure the second buffer is dword-aligned for NVME */
static uint8_t scratch_buf[2][SECTOR_COUNT4 * SECTOR_SIZE + 4];
#endif

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
#define BACKING_PATH "/"DISK_NAME_PHYS":"

static struct loopback_disk_access lo_access;
static FATFS fat_fs;
static struct fs_mount_t backing_mount = {
	.type = FS_FATFS,
	.mnt_point = BACKING_PATH,
	.fs_data = &fat_fs,
};
static const uint8_t zero_kb[1024] = {};
static void setup_loopback_backing(void)
{
	int rc;

	rc = fs_mkfs(FS_FATFS, (uintptr_t)&BACKING_PATH[1], NULL, 0);
	zassert_equal(rc, 0, "Failed to format backing file system");

	rc = fs_mount(&backing_mount);
	zassert_equal(rc, 0, "Failed to mount backing file system");

	struct fs_file_t f;

	fs_file_t_init(&f);
	rc = fs_open(&f, BACKING_PATH "/loopback.img", FS_O_WRITE | FS_O_CREATE);
	zassert_equal(rc, 0, "Failed to create backing file");
	for (int i = 0; i < 64; i++) {
		rc = fs_write(&f, zero_kb, sizeof(zero_kb));
		zassert_equal(rc, sizeof(zero_kb), "Failed to enlarge backing file");
	}
	rc = fs_close(&f);
	zassert_equal(rc, 0, "Failed to close backing file");

	rc = loopback_disk_access_register(&lo_access, BACKING_PATH "/loopback.img", DISK_NAME);
	zassert_equal(rc, 0, "Loopback disk access initialization failed");
}
#endif


#ifdef CONFIG_DISK_ACCESS_TEST_FS_FORMAT
/* NO_FORMAT: CONFIG_FS_FATFS_MOUNT_MKFS is on, so a mount would else format. */
static FATFS fs_fmt_fatfs;
static char fs_fmt_mnt[16];   /* "/<volume>:" of the fs-detected volume */
static struct fs_mount_t fs_fmt_mp = {
	.type = FS_FATFS,
	.fs_data = &fs_fmt_fatfs,
	.mnt_point = fs_fmt_mnt,
	.flags = FS_MOUNT_FLAG_USE_DISK_ACCESS | FS_MOUNT_FLAG_NO_FORMAT,
};
static bool fs_fmt_mounted;

/* The only two places mount state and disk power change. */
static int fs_fmt_mount(void)
{
	int rc;

	if (fs_fmt_mounted) {
		return 0;
	}

	rc = fs_mount(&fs_fmt_mp);
	if (rc == 0) {
		fs_fmt_mounted = true;
	}

	return rc;
}

static int fs_fmt_unmount(void)
{
	bool force_deinit = true;
	int rc = 0;

	if (fs_fmt_mounted) {
		rc = fs_unmount(&fs_fmt_mp);
		fs_fmt_mounted = false;
	}

	/* fatfs inits many times but deinits once, so only a forced deinit
	 * reaches refcount 0.
	 */
	if (fs_fmt_mp.storage_dev != NULL) {
		(void)disk_access_ioctl(fs_fmt_mp.storage_dev,
					DISK_IOCTL_CTRL_DEINIT, &force_deinit);
	}

	return rc;
}
#endif

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
/* Card-detect support for the fs test: mount/unmount happen only at startup and
 * in the plug callbacks, as in an application. WARNING: destructive.
 */
#define HP_TIMEOUT_S CONFIG_DISK_ACCESS_TEST_CARD_DETECT_TIMEOUT
#define HP_TIMEOUT   K_SECONDS(HP_TIMEOUT_S)

#define DETECT_SDHC_NODE DT_PARENT(DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_sdmmc_disk))

BUILD_ASSERT(DT_NODE_HAS_PROP(DETECT_SDHC_NODE, detect_gpios),
	     "CONFIG_DISK_ACCESS_TEST_CARD_DETECT needs detect-gpios on the sdhc node");

static const struct device *const detect_sdhc = DEVICE_DT_GET(DETECT_SDHC_NODE);
static const char *const hp_pdrv = CONFIG_SDMMC_VOLUME_NAME;

static K_SEM_DEFINE(hp_inserted_sem, 0, 1);
static atomic_t hp_removed_cnt;

static void hp_detect_cb(const struct device *dev, int reason, const void *user_data);

/* True when the card is not in the slot right now (reads the detect pin live). */
static bool hp_pulled(void)
{
	return sdhc_card_present(detect_sdhc) == 0;
}

/* Dispatch on the transition the driver reports, not on the pin level here. */
static void hp_detect_ctx_cb(const struct device *dev, int source, const void *user_data)
{
	ARG_UNUSED(dev);

	if (user_data == NULL) {
		return;
	}

	hp_detect_cb(dev, source, NULL);
}

/* Runs on the system workqueue, so the fs calls are safe. The counter is bumped
 * before unmounting so a transfer in flight can abandon its handle.
 */
static void hp_detect_cb(const struct device *dev, int reason, const void *user_data)
{
	int rc;

	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	if (reason == SDHC_INT_REMOVED) {
		atomic_inc(&hp_removed_cnt);
		rc = fs_fmt_unmount();
		TC_PRINT("hotplug: card removed, unmount rc=%d\n", rc);
	} else if (reason == SDHC_INT_INSERTED) {
		rc = fs_fmt_mount();
		TC_PRINT("hotplug: card inserted, mount rc=%d\n", rc);
		k_sem_give(&hp_inserted_sem);
	} else {
		TC_PRINT("hotplug: unknown reason=0x%x\n", reason);
	}
}

/* Enable the detect interrupts; returns the current card presence. */
static int hp_detect_start(void)
{
	int ret;
	int present;

	ret = sdhc_enable_interrupt(detect_sdhc, hp_detect_ctx_cb,
				    SDHC_INT_INSERTED | SDHC_INT_REMOVED, (void *)1);
	if (ret) {
		return ret;
	}

	present = sdhc_card_present(detect_sdhc);

	return present;
}

static void hp_detect_stop(void)
{
	(void)sdhc_disable_interrupt(detect_sdhc,
				    SDHC_INT_INSERTED | SDHC_INT_REMOVED);
}

/* Wait for an insertion; hp_detect_start() must have been called first. */
static void hp_wait_insert(void)
{
	int rc;

	TC_PRINT(">>> Please insert the SD card (waiting up to %d s)\n", HP_TIMEOUT_S);
	rc = k_sem_take(&hp_inserted_sem, HP_TIMEOUT);
	zassert_equal(rc, 0, "timed out waiting for the card to be inserted");
}
#else
/* Without card detect a pulled card cannot be told from a plain error. */
static inline bool hp_pulled(void)
{
	return false;
}
#endif /* CONFIG_DISK_ACCESS_TEST_CARD_DETECT */

/* Sets up test by initializing disk */
static void test_setup(void)
{
	int rc;
	uint32_t cmd_buf;

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
	/* Publish the volume the plug callbacks mount before arming them. */
	snprintk(fs_fmt_mnt, sizeof(fs_fmt_mnt), "/%s:", hp_pdrv);
	fs_fmt_mp.storage_dev = (void *)hp_pdrv;

	/* Booting with an empty slot is allowed: arm detect first, then wait. */
	if (sdhc_card_present(detect_sdhc) == 0) {
		TC_PRINT("card: NOT inserted at boot, waiting for insertion\n");
		rc = hp_detect_start();
		zassert_true(rc >= 0, "enable detect interrupt failed (rc=%d)", rc);
		hp_wait_insert();
	} else {
		TC_PRINT("card: INSERTED at boot\n");
		/* Enable detect for the tests that follow; no edge will fire now. */
		(void)hp_detect_start();
		/* A blank card fails here (NO_FORMAT); the fs test formats it. */
		rc = fs_fmt_mount();
		TC_PRINT("card: boot mount rc=%d\n", rc);
	}
#endif

#if defined(CONFIG_DISK_DRIVER_MMC) && defined(CONFIG_DISK_DRIVER_SDMMC)
	/* Both disk drivers are enabled and each one rejects a card that is not
	 * its own type (see disk_{mmc,sdmmc}_access_init). Probe the MMC volume
	 * first, then the SDMMC volume, and keep whichever one initializes for the
	 * inserted card. All subsequent tests then operate on it via disk_pdrv.
	 */
	static const char *const disk_candidates[] = {
		CONFIG_MMC_VOLUME_NAME,
		CONFIG_SDMMC_VOLUME_NAME,
	};

	disk_pdrv = NULL;
	for (int i = 0; i < ARRAY_SIZE(disk_candidates); i++) {
		rc = disk_access_init(disk_candidates[i]);
		if (rc == 0) {
			disk_pdrv = disk_candidates[i];
			TC_PRINT("Detected disk via \"%s\"\n", disk_pdrv);
			break;
		}
		TC_PRINT("disk \"%s\" init failed (rc=%d), trying next\n",
			 disk_candidates[i], rc);
	}
	zassert_not_null(disk_pdrv, "No matching disk found for inserted card");
#else
	rc = disk_access_init(disk_pdrv);
	zassert_equal(rc, 0, "Disk access initialization failed");
#endif

	rc = disk_access_status(disk_pdrv);
	zassert_equal(rc, DISK_STATUS_OK, "Disk status is not OK");

	rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_GET_SECTOR_COUNT, &cmd_buf);
	zassert_equal(rc, 0, "Disk ioctl get sector count failed");

	disk_sector_count = cmd_buf;

	rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_GET_SECTOR_SIZE, &cmd_buf);
	zassert_equal(rc, 0, "Disk ioctl get sector size failed");
	disk_sector_size = cmd_buf;
	TC_PRINT("Disk: %u sectors x %u bytes\n", disk_sector_count, disk_sector_size);

	/* We could allocate memory once we know the sector size, but instead
	 * just verify our assumed maximum size
	 */
	zassert_true(cmd_buf <= SECTOR_SIZE,
		"Test will fail, SECTOR_SIZE definition must be increased");
}

/* Reads sectors, verifying overflow does not occur */
static int read_sector(uint8_t *buf, uint32_t start, uint32_t num_sectors)
{
	int rc;

	/* Set up overflow canary */
	buf[num_sectors * disk_sector_size] = OVERFLOW_CANARY;
	rc = disk_access_read(disk_pdrv, buf, start, num_sectors);
	/* Check canary */
	zassert_equal(buf[num_sectors * disk_sector_size], OVERFLOW_CANARY,
		"Read overflowed requested length");
	return rc; /* Let calling function check return code */
}

/* Tests reading from a variety of sectors */
static void test_sector_read(uint8_t *buf, uint32_t num_sectors)
{
	int rc, sector;

	TC_PRINT("Testing reads of %u sectors\n", num_sectors);
	/* Read from disk sector 0*/
	rc = read_sector(buf, 0, num_sectors);
	zassert_equal(rc, 0, "Failed to read from sector zero");
	/* Read from a sector in the "middle" of the disk */
	if (disk_sector_count / 2 > num_sectors) {
		sector = disk_sector_count / 2 - num_sectors;
	} else {
		sector = 0;
	}

	rc = read_sector(buf, sector, num_sectors);
	zassert_equal(rc, 0, "Failed to read from mid disk sector");
	/* Read from the last sector */
	rc = read_sector(buf, disk_sector_count - 1, num_sectors);
	if (num_sectors == 1) {
		zassert_equal(rc, 0, "Failed to read from last sector");
	} else {
		zassert_not_equal(rc, 0, "Disk should fail to read out of sector bounds");
	}
}

/* Write sector of disk, and check the data to ensure it is valid
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
static int write_sector_checked(uint8_t *wbuf, uint8_t *rbuf,
			uint32_t start, uint32_t num_sectors)
{
	int rc, i;

	/* First, fill the write buffer with data */
	for (i = 0; i < num_sectors * disk_sector_size; i++) {
		wbuf[i] = (i & (~num_sectors));
	}
	/* Now write data to the sector */
	rc = disk_access_write(disk_pdrv, wbuf, start, num_sectors);
	if (rc) {
		return rc; /* Let calling function handle disk error */
	}
	/* Read back the written data into another buffer */
	memset(rbuf, 0, num_sectors * disk_sector_size);
	rc = read_sector(rbuf, start, num_sectors);
	if (rc) {
		return rc;
	}
	/* Check the read data versus the written data */
	zassert_mem_equal(wbuf, rbuf, num_sectors * disk_sector_size,
		"Read data did not match data written to disk");
	return rc;
}

/* Tests writing to a variety of sectors
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
static void test_sector_write(uint8_t *wbuf, uint8_t *rbuf, uint32_t num_sectors)
{
	int rc, sector;

	TC_PRINT("Testing writes of %u sectors\n", num_sectors);
	/* Write to disk sector zero */
	rc = write_sector_checked(wbuf, rbuf, 0, num_sectors);
	zassert_equal(rc, 0, "Failed to write to sector zero");
	/* Write to a sector in the "middle" of the disk */
	if (disk_sector_count / 2 > num_sectors) {
		sector = disk_sector_count / 2 - num_sectors;
	} else {
		sector = 0;
	}

	rc = write_sector_checked(wbuf, rbuf, sector, num_sectors);
	zassert_equal(rc, 0, "Failed to write to mid disk sector");
	/* Write to the last sector */
	rc = write_sector_checked(wbuf, rbuf, disk_sector_count - 1, num_sectors);
	if (num_sectors == 1) {
		zassert_equal(rc, 0, "Failed to write to last sector");
	} else {
		zassert_not_equal(rc, 0, "Disk should fail to write out of sector bounds");
	}
}

/* Test multiple reads in series, and reading from a variety of blocks */
ZTEST(disk_driver, test_read)
{
	int rc, i;

	/* Verify all 4 read sizes work */
	test_sector_read(scratch_buf[0], SECTOR_COUNT1);
	test_sector_read(scratch_buf[0], SECTOR_COUNT2);
	test_sector_read(scratch_buf[0], SECTOR_COUNT3);
	test_sector_read(scratch_buf[0], SECTOR_COUNT4);

	/* Verify that reading from the same location returns to same data */
	memset(scratch_buf[0], 0, SECTOR_COUNT1 * disk_sector_size);
	rc = read_sector(scratch_buf[0], 0, SECTOR_COUNT1);
	zassert_equal(rc, 0, "Failed to read from disk");
	for (i = 0; i < 10; i++) {
		/* Read from sector, and compare it to the first read */
		memset(scratch_buf[1], 0xff, SECTOR_COUNT1 * disk_sector_size);
		rc = read_sector(scratch_buf[1], 0, SECTOR_COUNT1);
		zassert_equal(rc, 0, "Failed to read from disk at same sector location");
		zassert_mem_equal(scratch_buf[1], scratch_buf[0],
				SECTOR_COUNT1 * disk_sector_size,
				"Multiple reads mismatch");
	}
}

/* test writing data, and then verifying it was written correctly.
 * WARNING: this test is destructive- it will overwrite data on the disk!
 */
ZTEST(disk_driver, test_write)
{
	int rc, i;

	/* Verify all 4 sector write sizes work */
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT1);
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT2);
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT3);
	test_sector_write(scratch_buf[0], scratch_buf[1], SECTOR_COUNT4);

	/* Verify that multiple writes to the same location work */
	for (i = 0; i < 10; i++) {
		/* Write to sector- helper function verifies written data is correct */
		rc = write_sector_checked(scratch_buf[0], scratch_buf[1], 0, SECTOR_COUNT1);
		zassert_equal(rc, 0, "Failed to write to disk at same sector location");
	}
}

#if defined(CONFIG_DISK_DRIVER_MMC) && defined(CONFIG_DISK_ACCESS_TEST_ERASE)
/* Verify a physical erase happened: write a pattern, erase, read back. A real
 * erase leaves sectors uniform (0x00 or 0xFF) and no longer holding the pattern.
 * WARNING: destructive.
 */
ZTEST(disk_driver, test_erase)
{
	const uint32_t start = 0;
	const uint32_t count = SECTOR_COUNT4;
	const uint32_t bytes = count * disk_sector_size;
	uint32_t range[2] = { start, start + count - 1 };
	uint32_t t0, us;
	uint8_t v;
	int rc;
	/* 1. Write 0xAA and confirm it is really on the card. */
	memset(scratch_buf[0], 0xAA, bytes);
	rc = disk_access_write(disk_pdrv, scratch_buf[0], start, count);
	zassert_equal(rc, 0, "write failed");
	memset(scratch_buf[1], 0, bytes);
	rc = disk_access_read(disk_pdrv, scratch_buf[1], start, count);
	zassert_equal(rc, 0, "read-back of pattern failed");
	zassert_mem_equal(scratch_buf[1], scratch_buf[0], bytes, "pattern not written");

	/* 2. Erase the range and time it (a real erase is not instant). */
	t0 = k_cycle_get_32();
	rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_ERASE_SECTORS, range);
	us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);
	zassert_equal(rc, 0, "erase ioctl failed (rc=%d)", rc);
	TC_PRINT("erase [%u..%u] took %u us\n", range[0], range[1], us);

	/* 3. Read back: must be uniform and no longer the 0xAA pattern. */
	memset(scratch_buf[1], 0xAA, bytes);
	rc = disk_access_read(disk_pdrv, scratch_buf[1], start, count);
	zassert_equal(rc, 0, "read-after-erase failed");
	v = scratch_buf[1][0];
	zassert_not_equal(v, 0xAA, "data unchanged - erase had no effect");
	zassert_true(v == 0x00 || v == 0xFF, "erased data not 0x00/0xFF (0x%02x)", v);
	for (uint32_t i = 0; i < bytes; i++) {
		zassert_equal(scratch_buf[1][i], v, "erase not uniform at byte %u", i);
	}
}

/* Erase the ENTIRE card (sector 0 .. last), then spot-check a few sectors read
 * back as the erased value. Destroys everything on the card; resets the FTL.
 */
ZTEST(disk_driver, test_erase_full)
{
	uint32_t range[2] = { 0, disk_sector_count - 1 };
	uint32_t probes[3];
	uint32_t t0, ms;
	uint8_t v;
	int rc;

	TC_PRINT("full erase of %u sectors (%u MB)...\n", disk_sector_count,
		 (uint32_t)(((uint64_t)disk_sector_count * disk_sector_size) >> 20));

	t0 = k_cycle_get_32();
	rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_ERASE_SECTORS, range);
	ms = k_cyc_to_ms_floor32(k_cycle_get_32() - t0);
	zassert_equal(rc, 0, "full erase ioctl failed (rc=%d)", rc);
	TC_PRINT("full erase took %u ms\n", ms);

	/* Spot-check first, middle and last sector. */
	probes[0] = 0;
	probes[1] = disk_sector_count / 2;
	probes[2] = disk_sector_count - 1;
	for (uint32_t p = 0; p < ARRAY_SIZE(probes); p++) {
		rc = disk_access_read(disk_pdrv, scratch_buf[0], probes[p], 1);
		zassert_equal(rc, 0, "read after full erase failed at %u", probes[p]);
		v = scratch_buf[0][0];
		zassert_true(v == 0x00 || v == 0xFF,
			     "sector %u not erased (0x%02x)", probes[p], v);
		for (uint32_t i = 0; i < disk_sector_size; i++) {
			zassert_equal(scratch_buf[0][i], v,
				      "sector %u not uniform at byte %u", probes[p], i);
		}
	}
}
#endif /* CONFIG_DISK_DRIVER_MMC && CONFIG_DISK_ACCESS_TEST_ERASE */

#ifdef CONFIG_DISK_ACCESS_TEST_POWER_CYCLE
/* Power-cycle the eMMC via CTRL_DEINIT/CTRL_INIT. Each iteration DEINITs
 * (refcount 1->0, real power-down) then INITs (0->1, real power-up); the loop is
 * balanced so it ends with refcount 1 and the card initialized.
 */
#define POWER_CYCLE_COUNT 100
ZTEST(disk_driver, test_power_cycle)
{
	int rc, i;

	zassert_equal(disk_access_status(disk_pdrv), DISK_STATUS_OK,
		      "disk not initialized at start (refcount != 1?)");

	for (i = 0; i < POWER_CYCLE_COUNT; i++) {
		/* Power down: refcount 1 -> 0 triggers the real deinit. */
		rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_CTRL_DEINIT, NULL);
		zassert_equal(rc, 0, "cycle %d: deinit failed (rc=%d)", i, rc);
		zassert_equal(disk_access_status(disk_pdrv), DISK_STATUS_UNINIT,
			      "cycle %d: disk still initialized after deinit", i);

		/* Let the power rail settle before bringing the card back up. */
		k_msleep(10);

		/* Power up: refcount 0 -> 1 triggers the real init. */
		rc = disk_access_ioctl(disk_pdrv, DISK_IOCTL_CTRL_INIT, NULL);
		zassert_equal(rc, 0, "cycle %d: init failed (rc=%d)", i, rc);
		zassert_equal(disk_access_status(disk_pdrv), DISK_STATUS_OK,
			      "cycle %d: disk not OK after init", i);

		if ((i % 10) == 9) {
			TC_PRINT("power cycle %d/%d ok\n", i + 1, POWER_CYCLE_COUNT);
		}
	}

	/* Sanity: the card must still be readable after all the power cycling. */
	rc = disk_access_read(disk_pdrv, scratch_buf[0], 0, 1);
	zassert_equal(rc, 0, "read failed after %d power cycles", POWER_CYCLE_COUNT);
}
#endif /* CONFIG_DISK_ACCESS_TEST_POWER_CYCLE */

#ifdef CONFIG_DISK_ACCESS_TEST_FS_FORMAT
/* Format the eMMC with FatFs, mount it, write a file, read it back and verify.
 *
 * The RTL87X3G fatfs_mkfs() re-applies translate_path() to dev_id, so it needs
 * the leading '/' too - hence fs_fmt_mnt ("/<volume>:") is used for both
 * mnt_point and the mkfs dev_id.
 * The "test_y_" prefix sorts it (ztest SORT_BY_NAME) after the functional tests
 * but before test_z_stress_rw, so the destructive full-card mkfs runs late.
 * WARNING: destructive, wipes the whole card.
 */
/* This test selects the volume purely through the fs layer: it tries to
 * fs_mkfs() the MMC volume first, then the SDMMC volume. fs_mkfs() internally
 * drives disk init (CTRL_INIT -> disk_{mmc,sdmmc}_access_init, which rejects a
 * card that is not its own type with -ENOTSUP), so the format fails on the
 * wrong-type volume and succeeds on the one matching the inserted card - no
 * disk_access_init() call is needed here. A rejected CTRL_INIT does not bump
 * the disk refcount, so the failed attempt leaves no residual state.
 * fs_fmt_mnt ("/<volume>:") is built at runtime from whichever volume wins.
 */
#define FS_FMT_FILE_NAME "/fmt_tst.bin"

/* SLC-cache slowdown / TRIM-recovery experiment parameters (see test body). */
#define FSX_FILE_A_NAME "/big_a.bin"
#define FSX_FILE_B_NAME "/big_b.bin"
#define FSX_CHUNK   (SECTOR_COUNT4 * SECTOR_SIZE)   /* ~15.5 KB reused buffer */
#define FSX_TARGET  (1024ULL * 1024 * 1024)         /* 1024 MB written per pass */
#define FSX_REPORT  (64ULL * 1024 * 1024)           /* log window: every 64 MB */

static int fs_fmt_run(void)
{
	static const char payload[] = "zephyr fatfs format test payload";
	/* fs-layer volume candidates: MMC ("EMMC") first, then SDMMC ("SD").
	 * Only the volumes whose disk driver is enabled in this build exist.
	 */
	static const char *const fs_vol_candidates[] = {
#ifdef CONFIG_DISK_DRIVER_MMC
		CONFIG_MMC_VOLUME_NAME,
#endif
#ifdef CONFIG_DISK_DRIVER_SDMMC
		CONFIG_SDMMC_VOLUME_NAME,
#endif
	};
	char readback[sizeof(payload)];
	char fmt_file[sizeof(fs_fmt_mnt) + sizeof(FS_FMT_FILE_NAME)];
	char file_a[sizeof(fs_fmt_mnt) + sizeof(FSX_FILE_A_NAME)];
	char file_b[sizeof(fs_fmt_mnt) + sizeof(FSX_FILE_B_NAME)];
	const char *vol = NULL;
	struct fs_file_t file;
	ssize_t n;
	int rc;
#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
	int removed_at = atomic_get(&hp_removed_cnt);
#endif

	/* fs_mkfs() requires the volume unmounted. */
	(void)fs_fmt_unmount();

	/* Select+format the volume matching the inserted card entirely through the
	 * fs layer: try the MMC volume, then the SDMMC volume. fs_mkfs() drives the
	 * card-type guard in each driver's init, so it fails on the wrong-type
	 * volume and succeeds on the right one. The first success is our volume.
	 */
	for (int i = 0; i < ARRAY_SIZE(fs_vol_candidates); i++) {
		snprintk(fs_fmt_mnt, sizeof(fs_fmt_mnt), "/%s:", fs_vol_candidates[i]);
		fs_fmt_mp.storage_dev = (void *)fs_vol_candidates[i];
		/* Format the whole card as FAT (default params: auto type/cluster). */
		rc = fs_mkfs(FS_FATFS, (uintptr_t)fs_fmt_mnt, NULL, 0);
		if (rc == 0) {
			vol = fs_vol_candidates[i];
			TC_PRINT("fs: formatted via volume \"%s\"\n", vol);
			break;
		}
		TC_PRINT("fs_mkfs on \"%s\" failed (rc=%d), trying next\n",
			 fs_fmt_mnt, rc);
	}
	if (vol == NULL) {
		/* No card matched: either absent or a genuine error. */
		return -ENODEV;
	}

	/* fs_fmt_mnt now holds "/<vol>:"; build the file paths. */
	snprintk(fmt_file, sizeof(fmt_file), "%s" FS_FMT_FILE_NAME, fs_fmt_mnt);
	snprintk(file_a, sizeof(file_a), "%s" FSX_FILE_A_NAME, fs_fmt_mnt);
	snprintk(file_b, sizeof(file_b), "%s" FSX_FILE_B_NAME, fs_fmt_mnt);

	/* Mount the freshly formatted volume. */
	rc = fs_fmt_mount();
	if (rc) {
		return hp_pulled() ? -ENODEV : rc;
	}

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
	if (atomic_get(&hp_removed_cnt) != removed_at) {
		return -ENODEV;
	}
#endif

	/* Write a file. */
	fs_file_t_init(&file);
	rc = fs_open(&file, fmt_file, FS_O_CREATE | FS_O_WRITE);
	if (rc) {
		return hp_pulled() ? -ENODEV : rc;
	}
	n = fs_write(&file, payload, sizeof(payload));
	if (n != (ssize_t)sizeof(payload)) {
		return hp_pulled() ? -ENODEV : -EIO;
	}
	if (fs_close(&file)) {
		return hp_pulled() ? -ENODEV : -EIO;
	}

	/* Idle the slot between the two transfers, as an application would. */
	TC_PRINT("fs: powering the card down between write and read\n");
	rc = fs_fmt_unmount();
	if (rc) {
		return hp_pulled() ? -ENODEV : rc;
	}
	rc = fs_fmt_mount();
	if (rc) {
		return hp_pulled() ? -ENODEV : rc;
	}
	TC_PRINT("fs: card powered back up\n");

	/* Read it back and verify byte-for-byte. */
	fs_file_t_init(&file);
	rc = fs_open(&file, fmt_file, FS_O_READ);
	if (rc) {
		return hp_pulled() ? -ENODEV : rc;
	}
	memset(readback, 0, sizeof(readback));
	n = fs_read(&file, readback, sizeof(readback));
	if (n != (ssize_t)sizeof(payload)) {
		return hp_pulled() ? -ENODEV : -EIO;
	}
	if (fs_close(&file)) {
		return hp_pulled() ? -ENODEV : -EIO;
	}
	if (memcmp(readback, payload, sizeof(payload)) != 0) {
		return -EILSEQ;
	}

	/* --- SLC-cache slowdown / TRIM-recovery experiment ----------------------
	 * Pass 0: write a ~900 MB file with a small reused buffer (no large RAM
	 *         needed) and log the per-64 MB write rate so the SLC-cache knee
	 *         becomes visible (fast until the ~0.9 GB budget, then a drop).
	 * Then delete that file: with CONFIG_FS_FATFS_USE_TRIM=y this issues
	 *         CTRL_TRIM -> DISK_IOCTL_ERASE_SECTORS -> mmc_erase, freeing the
	 *         blocks and refilling the fast SLC budget.
	 * Pass 1: write a second identical file. If it starts fast again, the TRIM
	 *         on delete recovered the speed; if it starts slow, it did not
	 *         (e.g. CONFIG_FS_FATFS_USE_TRIM disabled -> delete alone useless).
	 * WARNING: writes ~1.8 GB total, takes minutes.
	 */
	for (int pass = 0; pass < 2; pass++) {
		const char *path = (pass == 0) ? file_a : file_b;
		uint64_t written = 0;
		uint64_t win_bytes = 0, win_us = 0, next_report = FSX_REPORT;
		uint32_t seq = 0;

		TC_PRINT("fs-trim pass %d: writing %llu MB to %s\n",
			 pass, (unsigned long long)(FSX_TARGET >> 20), path);

		fs_file_t_init(&file);
		rc = fs_open(&file, path, FS_O_CREATE | FS_O_WRITE);
		if (rc) {
			return rc;
		}

		while (written < FSX_TARGET) {
			uint32_t t0;

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
			/* The removal callback already unmounted, so mp->fs is
			 * NULL: abandon the handle instead of closing it.
			 */
			if (atomic_get(&hp_removed_cnt) != removed_at) {
				return -ENODEV;
			}
#endif
			/* Vary content per chunk (avoid all-same, which some cards
			 * special-case); only a small buffer is ever in RAM.
			 */
			for (int b = 0; b < FSX_CHUNK; b++) {
				scratch_buf[0][b] = (uint8_t)(b + seq);
			}
			seq++;

			t0 = k_cycle_get_32();
			n = fs_write(&file, scratch_buf[0], FSX_CHUNK);
			win_us += k_cyc_to_us_floor64(k_cycle_get_32() - t0);
			if (n != (ssize_t)FSX_CHUNK) {
				TC_PRINT("fs-trim pass %d: fs_write short n=%d at %llu MB\n",
					 pass, (int)n, (unsigned long long)(written >> 20));
				/* Take the pull path (restart) instead of a hard failure. */
				if (hp_pulled()) {
					return -ENODEV;
				}
				(void)fs_close(&file);
				return -EIO;
			}
			written += FSX_CHUNK;
			win_bytes += FSX_CHUNK;

			if (written >= next_report) {
				TC_PRINT("fs-trim pass %d: written %llu MB, "
					 "write %llu KB/s\n",
					 pass, (unsigned long long)(written >> 20),
					 (unsigned long long)(win_us ?
						win_bytes * 1000000ULL / win_us / 1024ULL : 0));
				win_bytes = 0;
				win_us = 0;
				next_report += FSX_REPORT;
			}
		}

		fs_sync(&file);
		if (fs_close(&file)) {
			return hp_pulled() ? -ENODEV : -EIO;
		}

		if (pass == 0) {
			/* Delete file A -> CTRL_TRIM path. Time it: on a card that
			 * really erases, unlink of a big file is not instantaneous.
			 */
			uint32_t t0 = k_cycle_get_32();
			uint64_t unlink_ms;

			rc = fs_unlink(file_a);
			unlink_ms = k_cyc_to_us_floor64(k_cycle_get_32() - t0) / 1000ULL;
			if (rc) {
				return hp_pulled() ? -ENODEV : rc;
			}
			TC_PRINT("fs-trim: unlinked big_a in %llu ms (FS TRIM %s)\n",
				 (unsigned long long)unlink_ms,
				 IS_ENABLED(CONFIG_FS_FATFS_USE_TRIM) ?
					"enabled" : "DISABLED");
		}
	}

	/* Clean up file B before unmount. */
	rc = fs_unlink(file_b);
	if (rc) {
		return hp_pulled() ? -ENODEV : rc;
	}

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
	if (atomic_get(&hp_removed_cnt) != removed_at) {
		return -ENODEV;
	}
#endif

	/* Leave the volume mounted, as an application would between uses. */
	return 0;
}

#ifdef CONFIG_DISK_ACCESS_TEST_CARD_DETECT
/* A pull mid-run surfaces as -ENODEV; wait for a re-insert and restart. */
ZTEST(disk_driver, test_a_fs_format)
{
	int pulls = 0;
	int rc;

	rc = hp_detect_start();
	zassert_true(rc >= 0, "enable detect interrupt failed (rc=%d)", rc);
	if (rc == 0) {
		TC_PRINT("card: NOT inserted at test start, waiting\n");
	} else {
		TC_PRINT("card: INSERTED at test start\n");
	}

	while (true) {
		rc = fs_fmt_run();
		if (rc != -ENODEV) {
			break;
		}

		pulls++;

		TC_PRINT(">>> card pulled during fs R/W; waiting for the operator to "
			 "INSERT it again\n");
		hp_wait_insert();

		TC_PRINT("card re-inserted; restarting the fs test (%d pull(s))\n", pulls);
	}

	zassert_equal(rc, 0, "fs test failed (rc=%d) after %d pull(s)", rc, pulls);
	zassert_equal(disk_access_status(fs_fmt_mp.storage_dev), DISK_STATUS_OK,
		      "disk not restored to OK after fs test");

	hp_detect_stop();
}
#else
ZTEST(disk_driver, test_a_fs_format)
{
	zassert_equal(fs_fmt_run(), 0, "fs format/R/W failed");
}
#endif /* CONFIG_DISK_ACCESS_TEST_CARD_DETECT */
#endif /* CONFIG_DISK_DRIVER_MMC && CONFIG_DISK_ACCESS_TEST_FS_FORMAT */

#ifdef CONFIG_DISK_ACCESS_STRESS
/* Endless read/write/verify soak: sweeps the whole card in SECTOR_COUNT4-sized
 * windows, wraps at the end and repeats forever, logging (never aborting) on
 * error so error recovery is exercised continuously. The "test_z_" prefix sorts
 * it last (ztest SORT_BY_NAME) so its infinite loop can't starve other tests.
 * WARNING: destructive - overwrites the entire disk!
 */
ZTEST(disk_driver, test_z_stress_rw)
{
	uint32_t iter = 0;
	uint32_t sweep = 0;
	uint32_t err_count = 0;
	uint32_t start = 0;
	/* Sector where the current 10000-iteration write window began; the region
	 * [erase_from, start) is trimmed every 10000 iterations (see below).
	 */
	uint32_t erase_from = start;
	int rc, i;
	/* Cumulative bytes successfully transferred (64-bit, won't wrap). */
	uint64_t total_bytes = 0;
	/* Per-100-iteration window accumulators (reset after each report) for the
	 * average write/read rate; only time inside disk_access_write()/read().
	 */
	uint64_t win_wr_bytes = 0, win_rd_bytes = 0;
	uint64_t win_wr_us = 0, win_rd_us = 0;
	uint32_t t0;

	TC_PRINT("Starting endless full-card read/write stress (non-fatal on error)\n");

	while (1) {
		/* Number of sectors in this window: a full SECTOR_COUNT4 unless
		 * we are at a non-aligned tail near the end of the card.
		 */
		uint32_t n = SECTOR_COUNT4;

		if (start + n > disk_sector_count) {
			n = disk_sector_count - start;
		}

		iter++;

		for (i = 0; i < n * disk_sector_size; i++) {
			scratch_buf[0][i] = (uint8_t)(i + iter);
		}

		t0 = k_cycle_get_32();
		rc = disk_access_write(disk_pdrv, scratch_buf[0], start, n);
		win_wr_us += k_cyc_to_us_floor64(k_cycle_get_32() - t0);
		if (rc) {
			err_count++;
			TC_PRINT("iter %u: write sector %u failed rc=%d (errs=%u)\n",
				 iter, start, rc, err_count);
			goto advance;
		}
		total_bytes += (uint64_t)n * disk_sector_size;
		win_wr_bytes += (uint64_t)n * disk_sector_size;

		memset(scratch_buf[1], 0, n * disk_sector_size);
		t0 = k_cycle_get_32();
		rc = disk_access_read(disk_pdrv, scratch_buf[1], start, n);
		win_rd_us += k_cyc_to_us_floor64(k_cycle_get_32() - t0);
		if (rc) {
			err_count++;
			TC_PRINT("iter %u: read sector %u failed rc=%d (errs=%u)\n",
				 iter, start, rc, err_count);
			goto advance;
		}
		total_bytes += (uint64_t)n * disk_sector_size;
		win_rd_bytes += (uint64_t)n * disk_sector_size;

		if (memcmp(scratch_buf[0], scratch_buf[1], n * disk_sector_size) != 0) {
			err_count++;
			TC_PRINT("iter %u: verify sector %u mismatch (errs=%u)\n",
				 iter, start, err_count);
		}

advance:
		/* Advance to the next window; wrap to the start of the card and
		 * count a completed full-card sweep.
		 */
		start += n;
		if (start >= disk_sector_count) {
			start = 0;
			sweep++;
		}

		if ((iter % 100) == 0) {
			/* Report cumulative bytes (auto-scaled kB/MB/GB, 1024-based)
			 * and the last-100-iteration average write/read rate in KB/s.
			 */
			uint64_t disp = total_bytes;
			const char *unit = "B";

			if (total_bytes >= (1ULL << 30)) {
				disp = total_bytes * 100ULL >> 30;
				unit = "GB";
			} else if (total_bytes >= (1ULL << 20)) {
				disp = total_bytes * 100ULL >> 20;
				unit = "MB";
			} else if (total_bytes >= (1ULL << 10)) {
				disp = total_bytes * 100ULL >> 10;
				unit = "kB";
			} else {
				disp = total_bytes * 100ULL;
			}

			TC_PRINT("iter %u sweep %u sector %u, total errors %u, "
				 "total rw %llu.%02llu %s, "
				 "write %llu KB/s, read %llu KB/s\n",
				 iter, sweep, start, err_count,
				 (unsigned long long)(disp / 100),
				 (unsigned long long)(disp % 100), unit,
				 (unsigned long long)(win_wr_us ?
					win_wr_bytes * 1000000ULL / win_wr_us / 1024ULL : 0),
				 (unsigned long long)(win_rd_us ?
					win_rd_bytes * 1000000ULL / win_rd_us / 1024ULL : 0));

			win_wr_bytes = 0;
			win_rd_bytes = 0;
			win_wr_us = 0;
			win_rd_us = 0;
		}

		/* Every 10000 iterations, trim the region written by the previous
		 * 10000 iterations so its blocks are freed and the SLC-cache fast
		 * budget can be replenished. [erase_from, start) is the window just
		 * written; if start has wrapped below erase_from, trim to the end of
		 * the card and let the next window cover the wrapped-around head.
		 */
		if ((iter % 10000) == 0) {
			uint32_t e_end = (start > erase_from) ? start : disk_sector_count;

			if (e_end > erase_from) {
				uint32_t range[2] = { erase_from, e_end - 1 };
				int erc = disk_access_ioctl(disk_pdrv,
							    DISK_IOCTL_ERASE_SECTORS,
							    range);

				TC_PRINT("iter %u: erase [%u..%u] (%u sectors) rc=%d\n",
					 iter, range[0], range[1],
					 range[1] - range[0] + 1, erc);
			}
			erase_from = start;
		}
	}
}
#endif /* CONFIG_DISK_ACCESS_STRESS */

static void *disk_driver_setup(void)
{
#if defined(CONFIG_SOC_SERIES_RTL87X3G)
	WDG_Disable();
#endif

#ifdef CONFIG_DISK_DRIVER_LOOPBACK
	setup_loopback_backing();
#endif
	test_setup();

	return NULL;
}

ZTEST_SUITE(disk_driver, NULL, disk_driver_setup, NULL, NULL, NULL);
