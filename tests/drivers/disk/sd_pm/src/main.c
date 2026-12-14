/*
 * Copyright(c) 2025, Realtek Semiconductor Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * SD power-management test: walks the card through every ordering of bus off,
 * bus on, write file and enter DLPS, and traces what the driver did to the power
 * gpio and the pinctrl state (see README.txt for the per-item expectations).
 *
 * WARNING: destructive, the card is formatted. Needs an operator to plug and
 * unplug the card when asked.
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/fs/fs.h>
#include <ff.h>

#if defined(CONFIG_SOC_SERIES_RTL87X3G)
#include <trace.h>
#include <pm.h>
#include <wdg.h>
#endif

/* ------------------------------------------------------------------------- *
 * DLPS plumbing. The platform layer, not Zephyr, decides when to enter DLPS and
 * only does so while every check callback passes, so the test's own flag makes
 * "enter pm here and nowhere else" reproducible.
 * ------------------------------------------------------------------------- */
#if defined(CONFIG_PM_DEVICE) && defined(CONFIG_SOC_SERIES_RTL87X3G)
#define SD_PM_DLPS_SUPPORTED 1

static bool dlps_check_flag;
static atomic_t dlps_enter_cnt;
static atomic_t dlps_exit_cnt;

static bool sd_pm_check(void)
{
	return dlps_check_flag;
}

/* Store/restore run with the system clock stopped: DBG_DIRECT only. */
static void sd_pm_store(void)
{
	DBG_DIRECT("[sd_pm] >>> enter dlps #%d", (int)atomic_inc(&dlps_enter_cnt) + 1);
}

static void sd_pm_restore(void)
{
	DBG_DIRECT("[sd_pm] <<< exit dlps #%d", (int)atomic_inc(&dlps_exit_cnt) + 1);
}

static void sd_pm_dlps_init(void)
{
	dlps_check_flag = false;
	power_check_cb_register(sd_pm_check);
	power_stage_cb_register(sd_pm_store, POWER_STAGE_STORE);
	power_stage_cb_register(sd_pm_restore, POWER_STAGE_RESTORE);
}

/* One "enter pm" step: open the gate and sleep, which is also the wake source. */
static void sd_pm_enter(const char *what, uint32_t ms)
{
	int enters = (int)atomic_get(&dlps_enter_cnt);
	int exits = (int)atomic_get(&dlps_exit_cnt);

	TC_PRINT("--- enter pm (%s), %u ms ---\n", what, ms);
	dlps_check_flag = true;
	k_sleep(K_MSEC(ms));
	dlps_check_flag = false;

	/* The flag is already closed, so both counters are final here. */
	enters = (int)atomic_get(&dlps_enter_cnt) - enters;
	exits = (int)atomic_get(&dlps_exit_cnt) - exits;
	TC_PRINT("--- exit pm (%s): %d/%d dlps enter/exit ---\n", what, enters, exits);
	zassert_true(enters > 0, "system never entered DLPS during \"%s\" - another "
		     "check callback is vetoing it", what);
	zassert_equal(enters, exits, "DLPS enter/exit counts differ (%d/%d)", enters, exits);
}

/* Close the gate, so a mount/unmount is traced as one uninterrupted sequence. */
static void sd_pm_dlps_hold(void)
{
	dlps_check_flag = false;
}

/* Idle in DLPS until the operator plugs or unplugs the card: the detect gpio is
 * a wakeup source, so the plug event itself ends the wait. False on timeout.
 */
static bool sd_pm_enter_until(const char *what, struct k_sem *sem, uint32_t timeout_s)
{
	int enters = (int)atomic_get(&dlps_enter_cnt);
	int rc;

	/* Wait for a new event, not for a give an earlier item left behind. */
	k_sem_reset(sem);

	TC_PRINT("--- enter pm (%s), waiting up to %u s ---\n", what, timeout_s);
	dlps_check_flag = true;
	rc = k_sem_take(sem, K_SECONDS(timeout_s));
	dlps_check_flag = false;

	TC_PRINT("--- exit pm (%s): rc=%d, %d dlps cycle(s) ---\n", what, rc,
		 (int)atomic_get(&dlps_enter_cnt) - enters);

	return rc == 0;
}
#else
#define SD_PM_DLPS_SUPPORTED 0

static void sd_pm_dlps_init(void)
{
}

static void sd_pm_dlps_hold(void)
{
}

static void sd_pm_enter(const char *what, uint32_t ms)
{
	TC_PRINT("--- enter pm (%s) skipped, no DLPS support ---\n", what);
	k_sleep(K_MSEC(ms));
}

static bool sd_pm_enter_until(const char *what, struct k_sem *sem, uint32_t timeout_s)
{
	TC_PRINT("--- enter pm (%s) skipped, no DLPS support ---\n", what);
	k_sem_reset(sem);

	return k_sem_take(sem, K_SECONDS(timeout_s)) == 0;
}
#endif /* CONFIG_PM_DEVICE && CONFIG_SOC_SERIES_RTL87X3G */

/* ------------------------------------------------------------------------- *
 * Mount / bus state
 * ------------------------------------------------------------------------- */
#define SD_VOL     CONFIG_SDMMC_VOLUME_NAME
#define SD_MNT     "/" SD_VOL ":"
/* CONFIG_FS_FATFS_LFN is off, so both names have to fit 8.3. */
#define SD_FILE    SD_MNT "/sd_pm.bin"
#define SD_BIGFILE SD_MNT "/sd_pm_bg.bin"

#define SDHC_NODE  DT_PARENT(DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_sdmmc_disk))

BUILD_ASSERT(DT_NODE_HAS_PROP(SDHC_NODE, detect_gpios),
	     "the sd_pm test needs detect-gpios on the sdhc node");
BUILD_ASSERT(DT_NODE_HAS_PROP(SDHC_NODE, pwr_gpios),
	     "the sd_pm test needs pwr-gpios on the sdhc node");

static const struct device *const sdhc_dev = DEVICE_DT_GET(SDHC_NODE);

static FATFS sd_fatfs;
static struct fs_mount_t sd_mp = {
	.type = FS_FATFS,
	.fs_data = &sd_fatfs,
	.mnt_point = SD_MNT,
	.storage_dev = (void *)SD_VOL,
	/* NO_FORMAT: CONFIG_FS_FATFS_MOUNT_MKFS would else format on mount. */
	.flags = FS_MOUNT_FLAG_USE_DISK_ACCESS | FS_MOUNT_FLAG_NO_FORMAT,
};
static bool sd_mounted;

/* Bumped by the plug callbacks, so a test can confirm one really ran. */
static atomic_t sd_removed_cnt;
static atomic_t sd_inserted_cnt;
static K_SEM_DEFINE(sd_inserted_sem, 0, 1);
static K_SEM_DEFINE(sd_removed_sem, 0, 1);

#define SD_PM_PLUG_TIMEOUT_S CONFIG_SD_PM_TEST_PLUG_TIMEOUT

/* bus on: the mount is what powers the card up (CTRL_INIT -> SDHC_POWER_ON). */
static int sd_bus_on(void)
{
	int rc;

	if (sd_mounted) {
		return 0;
	}

	rc = fs_mount(&sd_mp);
	if (rc == 0) {
		sd_mounted = true;
	}

	return rc;
}

/* bus off: unmount, then force the disk refcount to zero. fatfs inits many times
 * but deinits once, so without the force flag the card would stay powered.
 */
static int sd_bus_off(void)
{
	bool force_deinit = true;
	int rc = 0;

	if (sd_mounted) {
		rc = fs_unmount(&sd_mp);
		sd_mounted = false;
	}

	(void)disk_access_ioctl(SD_VOL, DISK_IOCTL_CTRL_DEINIT, &force_deinit);

	return rc;
}

static bool sd_card_in_slot(void)
{
	return sdhc_card_present(sdhc_dev) == 1;
}

/* ------------------------------------------------------------------------- *
 * Hot-plug: a plug mounts, a pull unmounts+deinits, nothing else does.
 * ------------------------------------------------------------------------- */
static void sd_detect_cb(const struct device *dev, int reason, const void *user_data)
{
	int rc;

	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	/* Can run with an "enter pm" step's gate still open. */
	sd_pm_dlps_hold();

	if (reason == SDHC_INT_REMOVED) {
		atomic_inc(&sd_removed_cnt);
		rc = sd_bus_off();
		TC_PRINT("hotplug: removed, unmount+deinit rc=%d\n", rc);
		k_sem_give(&sd_removed_sem);
	} else if (reason == SDHC_INT_INSERTED) {
		atomic_inc(&sd_inserted_cnt);
		rc = sd_bus_on();
		TC_PRINT("hotplug: inserted, mount rc=%d\n", rc);
		k_sem_give(&sd_inserted_sem);
	} else {
		TC_PRINT("hotplug: unknown reason 0x%x\n", reason);
	}
}

static void sd_detect_ctx_cb(const struct device *dev, int source, const void *user_data)
{
	if (user_data == NULL) {
		return;
	}

	sd_detect_cb(dev, source, NULL);
}

static int sd_detect_start(void)
{
	return sdhc_enable_interrupt(sdhc_dev, sd_detect_ctx_cb,
				     SDHC_INT_INSERTED | SDHC_INT_REMOVED, (void *)1);
}

/* ------------------------------------------------------------------------- *
 * write file: one write + one read-back, verified.
 * ------------------------------------------------------------------------- */
static const char sd_payload[] = "sd pm test payload";

static int sd_write_file(void)
{
	struct fs_file_t file;
	ssize_t n;
	int rc;

	if (!sd_mounted) {
		return -ENODEV;
	}

	fs_file_t_init(&file);
	rc = fs_open(&file, SD_FILE, FS_O_CREATE | FS_O_WRITE);
	if (rc) {
		return rc;
	}

	n = fs_write(&file, sd_payload, sizeof(sd_payload));
	rc = fs_close(&file);
	if (n != (ssize_t)sizeof(sd_payload)) {
		return (n < 0) ? (int)n : -EIO;
	}

	return rc;
}

static int sd_read_file(void)
{
	char readback[sizeof(sd_payload)];
	struct fs_file_t file;
	ssize_t n;
	int rc;

	if (!sd_mounted) {
		return -ENODEV;
	}

	fs_file_t_init(&file);
	rc = fs_open(&file, SD_FILE, FS_O_READ);
	if (rc) {
		return rc;
	}

	memset(readback, 0, sizeof(readback));
	n = fs_read(&file, readback, sizeof(readback));
	rc = fs_close(&file);
	if (n != (ssize_t)sizeof(sd_payload)) {
		return (n < 0) ? (int)n : -EIO;
	}
	if (rc) {
		return rc;
	}

	return memcmp(readback, sd_payload, sizeof(sd_payload)) == 0 ? 0 : -EILSEQ;
}

/* "write file" as the test uses it: write, read back, verify. */
static int sd_write_and_verify(void)
{
	int rc = sd_write_file();

	if (rc) {
		return rc;
	}

	return sd_read_file();
}

/* ------------------------------------------------------------------------- *
 * Test items. Each one depends on the state the previous one left behind, and
 * the linker sorts the ztest section by name: do not renumber, and keep
 * CONFIG_ZTEST_SHUFFLE off.
 * ------------------------------------------------------------------------- */

/* 01: enter pm straight from boot. power_mode is still OFF, so neither
 * pm_action branch runs: expect no pinctrl and no pwr gpio line.
 */
ZTEST(sd_pm, test_01_pm_from_boot)
{
	zassert_false(sd_mounted, "the card must not be mounted yet");
	sd_pm_enter("boot state, card never powered", 1000);
}

/* 02: bus off -> enter pm. Both are no-ops from the boot state, so expect no
 * line at all; a pwr gpio 0 -> 1 would mean the deinit path powers the card up.
 */
ZTEST(sd_pm, test_02_bus_off_then_pm)
{
	int rc = sd_bus_off();

	TC_PRINT("bus off rc=%d\n", rc);
	sd_pm_enter("bus off", 1000);
}

/* 03: bus off -> bus on, no DLPS in between. Expect pwr gpio 0 -> 1 and pinctrl
 * bus_off -> default, the pure runtime transition.
 */
ZTEST(sd_pm, test_03_bus_on_no_pm)
{
	int rc;

	zassert_true(sd_card_in_slot(), "insert the card before running this test");

	rc = sd_bus_on();
	if (rc != 0) {
		/* Blank card: format once, then mount for real. Back to bus off
		 * first, fs_mkfs() needs the volume unmounted.
		 */
		TC_PRINT("mount rc=%d, formatting\n", rc);
		(void)sd_bus_off();
		rc = fs_mkfs(FS_FATFS, (uintptr_t)SD_MNT, NULL, 0);
		zassert_equal(rc, 0, "fs_mkfs failed (rc=%d)", rc);
		/* mkfs powered the card up, so start the transition over. */
		(void)sd_bus_off();
		rc = sd_bus_on();
	}
	zassert_equal(rc, 0, "bus on (mount) failed (rc=%d)", rc);
}

/* 04: enter pm with the bus on and idle. Expect pinctrl default -> sleep on
 * entry and sleep -> default on exit, with no pwr gpio line.
 */
ZTEST(sd_pm, test_04_bus_on_then_pm)
{
	zassert_true(sd_mounted, "the card must be mounted here");
	sd_pm_enter("bus on, idle", 1000);
}

/* 05: write straight out of the previous DLPS cycle with no re-mount. Fails if
 * resume did not restore the controller or left the pins in sleep.
 */
ZTEST(sd_pm, test_05_write_after_wake)
{
	int rc = sd_write_and_verify();

	zassert_equal(rc, 0, "write+verify after wake failed (rc=%d)", rc);
}

/* 06: as 04, but entering DLPS right after a transfer rather than from idle. */
ZTEST(sd_pm, test_06_write_then_pm)
{
	int rc = sd_write_and_verify();

	zassert_equal(rc, 0, "write+verify failed (rc=%d)", rc);
	sd_pm_enter("bus on, right after a transfer", 1000);
}

/* 07: two DLPS cycles back to back. The second must produce exactly the same
 * transitions as the first; catches a resume that only restores the pins once.
 */
ZTEST(sd_pm, test_07_pm_twice_bus_on)
{
	zassert_true(sd_mounted, "the card must be mounted here");
	sd_pm_enter("bus on, cycle 1 of 2", 1000);
	sd_pm_enter("bus on, cycle 2 of 2", 1000);
	zassert_equal(sd_write_and_verify(), 0, "card unusable after two DLPS cycles");
}

/* 08: enter pm with the bus on, wake on a card removal. Resume runs before the
 * callback, so expect sleep -> default and then pwr 1 -> 0, default -> bus_off.
 */
ZTEST(sd_pm, test_08_pm_wait_removal)
{
	int removed = (int)atomic_get(&sd_removed_cnt);

	zassert_true(sd_mounted, "the card must be mounted here");
	TC_PRINT(">>> please REMOVE the SD card\n");
	zassert_true(sd_pm_enter_until("bus on, waiting for removal", &sd_removed_sem,
				       SD_PM_PLUG_TIMEOUT_S),
		     "timed out waiting for the card to be removed");
	zassert_true((int)atomic_get(&sd_removed_cnt) > removed, "no removal callback ran");
	zassert_false(sd_mounted, "the removal callback did not unmount");

	/* Once more with the card powered down: this cycle must be silent, a
	 * sleep state here would be driving an unpowered card's lines.
	 */
	sd_pm_enter("bus off, after the removal", 1000);
}

/* 09: mount and write with an empty slot. Both must fail without powering
 * anything up; catches a "deinit then silently re-init" power leak.
 */
ZTEST(sd_pm, test_09_bus_on_no_card)
{
	int rc;

	zassert_false(sd_card_in_slot(), "the slot must be empty here");

	rc = sd_bus_on();
	TC_PRINT("bus on with an empty slot rc=%d (expected non-zero)\n", rc);
	zassert_not_equal(rc, 0, "mount succeeded with no card in the slot");
	zassert_false(sd_mounted, "mount failed but left the volume mounted");

	/* And a write must fail too, without powering anything up. */
	rc = sd_write_and_verify();
	TC_PRINT("write with an empty slot rc=%d (expected non-zero)\n", rc);
	zassert_not_equal(rc, 0, "write succeeded with no card in the slot");
}

/* 10: enter pm with the bus off, wake on a card insertion. No pinctrl line on
 * entry or exit, then the callback drives pwr 0 -> 1 and bus_off -> default.
 */
ZTEST(sd_pm, test_10_pm_wait_insertion)
{
	int inserted = (int)atomic_get(&sd_inserted_cnt);

	zassert_false(sd_mounted, "the card must not be mounted here");
	TC_PRINT(">>> please INSERT the SD card\n");
	zassert_true(sd_pm_enter_until("bus off, waiting for insertion", &sd_inserted_sem,
				       SD_PM_PLUG_TIMEOUT_S),
		     "timed out waiting for the card to be inserted");
	zassert_true((int)atomic_get(&sd_inserted_cnt) > inserted, "no insertion callback ran");
	zassert_true(sd_mounted, "the insertion callback did not mount");
}

/* 11: write on a card the insertion callback brought up, then enter pm. The
 * explicit bus on is a no-op, the callback already mounted.
 */
ZTEST(sd_pm, test_11_write_after_insertion)
{
	zassert_equal(sd_bus_on(), 0, "bus on after insertion failed");
	zassert_equal(sd_write_and_verify(), 0, "write+verify after insertion failed");
	sd_pm_enter("bus on, after an insertion", 1000);
}

/* 12: pull the card in the middle of a long write. The write must fail rather
 * than hang, and the removal callback must still unmount and power down.
 */
ZTEST(sd_pm, test_12_pull_during_write)
{
	static uint8_t chunk[4096] __aligned(32);
	int removed = (int)atomic_get(&sd_removed_cnt);
	struct fs_file_t file;
	ssize_t n = 0;
	int rc;

	zassert_true(sd_mounted, "the card must be mounted here");

	memset(chunk, 0xA5, sizeof(chunk));

	/* An earlier item may have left a give behind. */
	k_sem_reset(&sd_removed_sem);

	fs_file_t_init(&file);
	rc = fs_open(&file, SD_BIGFILE, FS_O_CREATE | FS_O_WRITE);
	zassert_equal(rc, 0, "open for the long write failed (rc=%d)", rc);

	TC_PRINT(">>> please REMOVE the SD card while this writes\n");
	for (int i = 0; i < 8192; i++) {
		n = fs_write(&file, chunk, sizeof(chunk));
		if (n != (ssize_t)sizeof(chunk)) {
			break;
		}
		if ((int)atomic_get(&sd_removed_cnt) != removed) {
			break;
		}
	}
	TC_PRINT("long write stopped: n=%d, removals=%d\n", (int)n,
		 (int)atomic_get(&sd_removed_cnt) - removed);

	/* The write notices the card first - it fails on the bus in microseconds,
	 * while the detect pin still owes a debounce window - so a failed write
	 * with no removal counted yet is the expected ordering, not a bug.
	 */
	if (n == (ssize_t)sizeof(chunk)) {
		(void)fs_close(&file);
		zassert_unreachable("8192 chunks written and the card was never pulled");
	}

	if ((int)atomic_get(&sd_removed_cnt) == removed) {
		zassert_equal(k_sem_take(&sd_removed_sem, K_SECONDS(5)), 0,
			      "the write failed (n=%d) but no removal callback followed, so "
			      "the card was not what stopped it", (int)n);
	}

	zassert_true((int)atomic_get(&sd_removed_cnt) > removed, "no removal callback ran");
	zassert_false(sd_mounted, "the removal callback did not unmount");

	/* The mount point is gone, so abandon the handle rather than close it. */

	sd_pm_enter("bus off, after a pull mid-write", 1000);
}

/* 13: back to a usable card, so the run does not end on a pulled one. */
ZTEST(sd_pm, test_13_recover)
{
	if (!sd_card_in_slot()) {
		TC_PRINT(">>> please INSERT the SD card\n");
		zassert_true(sd_pm_enter_until("bus off, waiting for insertion",
					       &sd_inserted_sem, SD_PM_PLUG_TIMEOUT_S),
			     "timed out waiting for the card to be inserted");
	}

	zassert_equal(sd_bus_on(), 0, "final bus on failed");
	zassert_equal(sd_write_and_verify(), 0, "final write+verify failed");
	TC_PRINT("bus off to finish\n");
	zassert_equal(sd_bus_off(), 0, "final bus off failed");
}

static void *sd_pm_setup(void)
{
	int rc;

#if defined(CONFIG_SOC_SERIES_RTL87X3G)
	/* A full-card fs_mkfs() and the waits for the operator both run far
	 * past the watchdog window.
	 */
	WDG_Disable();
#endif

	zassert_true(device_is_ready(sdhc_dev), "SDHC device not ready");

	sd_pm_dlps_init();
	TC_PRINT("sd_pm: DLPS %s\n", SD_PM_DLPS_SUPPORTED ? "enabled" : "NOT SUPPORTED");

	rc = sd_detect_start();
	zassert_equal(rc, 0, "enabling the detect interrupt failed (rc=%d)", rc);

	TC_PRINT("sd_pm: card %s at boot\n", sd_card_in_slot() ? "PRESENT" : "ABSENT");

	/* Items 01 and 02 only mean something with a card in the slot, so wait
	 * for one here - from pm, since that path has never run set_io() yet.
	 */
	if (!sd_card_in_slot()) {
		TC_PRINT(">>> no card at boot, please INSERT the SD card\n");
		zassert_true(sd_pm_enter_until("boot state, waiting for insertion",
					       &sd_inserted_sem, SD_PM_PLUG_TIMEOUT_S),
			     "timed out waiting for a card before the first test item");

		/* The callback mounted it, so undo that: 01 and 02 want the
		 * untouched boot state back.
		 */
		rc = sd_bus_off();
		zassert_equal(rc, 0, "bus off after the boot insertion failed (rc=%d)", rc);
	}

	return NULL;
}

ZTEST_SUITE(sd_pm, NULL, sd_pm_setup, NULL, NULL, NULL);
