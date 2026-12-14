/*
 * Copyright(c) 2025, Realtek Semiconductor Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT realtek_rtl87x3g_sdhc

#include <zephyr/kernel.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <soc.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pinctrl/rtl87x3g_pinctrl.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/rtl87x3g_clock_control.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/policy.h>
#include <math.h>

#include "rtl876x_sdio.h"
#include "clock.h"
#include "trace.h"
#ifdef CONFIG_PM_DEVICE
#include "power_manager_unit_platform.h"
#endif

LOG_MODULE_REGISTER(sdhc, CONFIG_SDHC_LOG_LEVEL);

#define PINCTRL_STATE_INTERRUPT (PINCTRL_STATE_PRIV_START + 1)

BUILD_ASSERT(CONFIG_HEAP_MEM_POOL_SIZE > (2 * sizeof(SDIO_ADMA2TypeDef)));

#define SDIO_HOST_INIT_TIMEOUT ((uint32_t)0xFFFFFF)

#define SD_BUS_WIDTH_1B 0x00
#define SD_BUS_WIDTH_4B 0x02
#define SDH_RSP0        ((uint32_t)0x00000000)
#define SDH_RSP2        ((uint32_t)0x00000004)
#define SDH_RSP4        ((uint32_t)0x00000008)
#define SDH_RSP6        ((uint32_t)0x0000000C)
#define SDH_TRANS_INT                           SDIO_INT_TF_CMPL

#define SW_RST_FOR_DAT_LINE_MASK        BIT2
#define SW_RST_FOR_CMD_LINE_MASK        BIT1
#define SW_RST_FOR_ALL_MASK             BIT0

#define COMMAND_INHIBIT_DAT_MASK        BIT1
#define COMMAND_INHIBIT_CMD_MASK        BIT0

#define DAT3_0_LINE_SIGNAL_LEVEL_MASK   (BIT23 | BIT22 | BIT21 | BIT20)

#define SDHC_WAIT_SPIN_MS_THRESHOLD     CONFIG_SDHC_RTL87X3G_WAIT_SPIN_MS_THRESHOLD

#define SDHC_SRC_CLOCK_100M             100000000
#define SDHC_SRC_CLOCK_40M              40000000
/* Bus clock above which PLL1 is worth the power, once tuning lets the bus pick. */
#define SDHC_SRC_CLOCK_PLL1_MIN_BUS     20000000
/* The sampling delay enumeration runs on, before tuning measures one. */
#define SDHC_BUS_DELAY_DEFAULT          0

extern void SDH_ClockCmd(SDIO_TypeDef *SDIOx, FunctionalState NewState);
extern void SDH_PlugAndErrorIntConfig(SDIO_TypeDef *SDIOx);
static int sdhc_rtl87x3g_reset(const struct device *dev);
static int sdhc_rtl87x3g_detect_read(const struct device *dev);
static bool sdhc_rtl87x3g_detect_available(const struct device *dev);
static bool sdhc_rtl87x3g_card_removed(const struct device *dev);

static uint32_t div_values[] = {1, 2, 4, 8, 16, 32, 64, 128, 256};
static uint32_t div_params[] = {SDIO_CLOCK_DIV_1,  SDIO_CLOCK_DIV_2,   SDIO_CLOCK_DIV_4,
				SDIO_CLOCK_DIV_8,  SDIO_CLOCK_DIV_16,  SDIO_CLOCK_DIV_32,
				SDIO_CLOCK_DIV_64, SDIO_CLOCK_DIV_128, SDIO_CLOCK_DIV_256};
typedef enum {
	SD_RESP_NO,
	SD_RSP_LEN_136,
	SD_RSP_LEN_48,
	SD_RSP_LEN_48_CHK_BUSY
} T_SD_RSP_TYPE;

typedef struct {
	uint32_t cmd;
	uint32_t argument;
	bool with_data;
	bool cmd_idx_check;
	bool cmd_crc_check;
	uint32_t resp_len;
} T_SDH_CMD_CFG;

typedef struct {
	bool is_read_dir;
	bool cmd12_auto_enable;
	uint32_t buf;
	uint16_t blk_size;
	uint16_t blk_count;
} T_SDH_DATA_CFG;

#ifdef CONFIG_PM_DEVICE
typedef struct {
	uint32_t sdhc_reg[15];
} SDHCStoreReg_Typedef;
#endif

struct sdhc_rtl87x3g_config {
	const SDIO_TypeDef *sdio_base;
	const uint16_t clkid;
	const struct pinctrl_dev_config *pcfg;
	const struct gpio_dt_spec pwr_gpio;
	const struct gpio_dt_spec int_gpio;
	const struct gpio_dt_spec detect_gpio;
	void (*sd_irq_connect)(void);
	void (*sd_irq_enable)(void);
	void (*sd_irq_disable)(void);
	uint8_t pin_group;
	struct sdhc_host_props props;
};

struct sdhc_rtl87x3g_data {
	const struct device *dev;
	struct gpio_callback int_gpio_cb;
	struct gpio_callback detect_gpio_cb;
	struct k_work detect_work;
	struct k_work sdio_work;
	int detect_sources;
	bool card_present;
	uint8_t bus_width;
	uint32_t src_clock;
	uint32_t bus_clock;
	enum sdhc_power power_mode;
	enum sdhc_timing_mode timing;
	struct k_mutex s_request_mutex;
	sdhc_interrupt_cb_t cb;
	void *user_data;
	bool sdio_int_en;
	bool sdio_int_masked;
	bool initialized;
	bool tuned;
	bool tuning;
	/* Set once tuning starts: the source clock then follows the bus clock
	 * instead of staying pinned to PLL1 100MHz.
	 */
	bool src_follows_bus;
	/* Whether a source clock request is held with the platform. Not implied by
	 * src_clock: dropping the request leaves the mux on the 40MHz source.
	 */
	bool src_requested;
	uint32_t bus_delay;
	/* The delay tuning measured, kept across a bus off so the card can pick it
	 * back up without sweeping again. Valid while tuned.
	 */
	uint32_t tuned_bus_delay;
	uint16_t sdio_err_status;
	bool recovery_failed;
	uint8_t cur_cmd;
	uint8_t pin_state;
	int8_t pwr_level;
#ifdef CONFIG_PM_DEVICE
	SDHCStoreReg_Typedef store_buf;
#endif
};

typedef struct {
	SDIO_ADMA2TypeDef *SDIO_ADMA2_DescTab;
} T_SDH_PROP;

extern T_SDH_PROP sdh_prop[2];

#ifdef CONFIG_PM_DEVICE
/* Hold DLPS off for the duration of a command: suspending mid-command cuts the
 * controller's power domain away from a card that is still answering. Shared by
 * all instances, since a check callback takes no context.
 */
static atomic_t sdhc_dlps_block_cnt;

typedef PMCheckResult (*POWERCheckFunc)();
extern int32_t power_check_cb_register(POWERCheckFunc func);

static PMCheckResult sdhc_rtl87x3g_pm_check(void)
{
	return (atomic_get(&sdhc_dlps_block_cnt) == 0) ? PM_CHECK_PASS : PM_CHECK_FAIL;
}

static void sdhc_rtl87x3g_dlps_block(void)
{
	atomic_val_t prev = atomic_inc(&sdhc_dlps_block_cnt);

	ARG_UNUSED(prev);
}

static void sdhc_rtl87x3g_dlps_unblock(void)
{
	atomic_val_t prev = atomic_dec(&sdhc_dlps_block_cnt);

	__ASSERT(prev > 0, "sdhc DLPS block count underflow");

	ARG_UNUSED(prev);
}
#else
#define sdhc_rtl87x3g_dlps_block()   do { } while (0)
#define sdhc_rtl87x3g_dlps_unblock() do { } while (0)
#endif /* CONFIG_PM_DEVICE */

/* Last pinctrl state / power gpio level the driver applied; unset means it has
 * not touched them since boot.
 */
#define SDHC_PIN_STATE_UNSET 0xFFU
#define SDHC_PWR_LEVEL_UNSET (-1)

#ifdef CONFIG_SDHC_RTL87X3G_PIN_LOG
static const char *sdhc_pin_state_str(uint8_t state)
{
	switch (state) {
	case PINCTRL_STATE_DEFAULT:
		return "default";
	case PINCTRL_STATE_SLEEP:
		return "sleep";
	case PINCTRL_STATE_INTERRUPT:
		return "interrupt";
	case PINCTRL_STATE_BUS_OFF:
		return "bus_off";
	case SDHC_PIN_STATE_UNSET:
		return "unset";
	default:
		return "?";
	}
}
#endif

static int sdhc_rtl87x3g_pinctrl_apply(const struct device *dev, uint8_t state, const char *who)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	int ret = pinctrl_apply_state(cfg->pcfg, state);

#ifdef CONFIG_SDHC_RTL87X3G_PIN_LOG
	if (ret == -ENOENT) {
		/* Not defined by the board: fine for the optional sleep and
		 * interrupt states, the pins just stay where they were.
		 */
		DBG_DIRECT("[sdhc] pinctrl %s kept, no \"%s\" state on this board (%s)",
			   sdhc_pin_state_str(data->pin_state), sdhc_pin_state_str(state), who);
	} else if (ret < 0) {
		DBG_DIRECT("[sdhc] pinctrl %s -> %s FAILED %d (%s)",
			   sdhc_pin_state_str(data->pin_state), sdhc_pin_state_str(state), ret, who);
	} else if (data->pin_state != state) {
		DBG_DIRECT("[sdhc] pinctrl %s -> %s (%s)", sdhc_pin_state_str(data->pin_state),
			   sdhc_pin_state_str(state), who);
	}
#else
	ARG_UNUSED(who);
#endif

	if (ret == 0) {
		data->pin_state = state;
	}

	return ret;
}

static void sdhc_rtl87x3g_pwr_set(const struct device *dev, int level, const char *who)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;

	if (!cfg->pwr_gpio.port) {
		return;
	}

	gpio_pin_set_dt(&cfg->pwr_gpio, level);

#ifdef CONFIG_SDHC_RTL87X3G_PIN_LOG
	if (data->pwr_level != level) {
		DBG_DIRECT("[sdhc] pwr gpio %d -> %d (%s)", data->pwr_level, level, who);
	}
#else
	ARG_UNUSED(who);
#endif

	data->pwr_level = level;
}

static void SDH_SendCommand(SDIO_TypeDef *SDIOx, T_SDH_CMD_CFG *p_sdh_cmd)
{
	SDIO_CmdInitTypeDef SDIO_CmdInitStructure;

	SDIO_CmdInitStructure.SDIO_Argument = p_sdh_cmd->argument;
	SDIO_CmdInitStructure.SDIO_CmdIndex = p_sdh_cmd->cmd;
	SDIO_CmdInitStructure.SDIO_CmdType = NORMAL;
	SDIO_CmdInitStructure.SDIO_DataPresent = p_sdh_cmd->with_data;
	SDIO_CmdInitStructure.SDIO_CmdIdxCheck = p_sdh_cmd->cmd_idx_check;
	SDIO_CmdInitStructure.SDIO_CmdCrcCheck = p_sdh_cmd->cmd_crc_check;
	SDIO_CmdInitStructure.SDIO_ResponseType = p_sdh_cmd->resp_len;
	SDIO_SendCommand(SDIOx, &SDIO_CmdInitStructure);
}

static int SDH_WaitCmdLineIdle(const struct device *dev, uint32_t timeout_ms)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *SDIOx = (SDIO_TypeDef *)cfg->sdio_base;
	int64_t start_time = k_uptime_get();
	int64_t elapsed;

	while (SDIO_GetFlagStatus(SDIOx, SDIO_FLAG_CMD_INHIBIT) == SET) {
		elapsed = k_uptime_get() - start_time;

		if (elapsed >= timeout_ms) {
			return -EIO;
		}

		/* Spin first so a fast command is not charged a tick, then yield:
		 * the detect workqueue shares this cooperative priority.
		 */
		if (SDHC_WAIT_SPIN_MS_THRESHOLD != 0 && elapsed >= SDHC_WAIT_SPIN_MS_THRESHOLD) {
			k_sleep(K_MSEC(1));
		}

		if (sdhc_rtl87x3g_card_removed(dev)) {
			return -ENODEV;
		}
	}

	return 0;
}

static int SDH_WaitCmdDatComplete(const struct device *dev, uint32_t timeout_ms)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *SDIOx = (SDIO_TypeDef *)cfg->sdio_base;
	int64_t start_time = k_uptime_get();
	int64_t elapsed;

	/* Wait for DAT-inhibit to clear. A data CRC still completes, so only a
	 * genuine stall (inhibit never clears) hits the timeout and fails.
	 */
	while (SDIO_GetFlagStatus(SDIOx, SDIO_FLAG_CMD_DAT_INHIBIT) == SET) {
		elapsed = k_uptime_get() - start_time;

		if (elapsed >= timeout_ms) {
			LOG_ERR("WaitCmdDat: TIMEOUT cmd %u after %ums, no idle "
				"(present 0x%x)", data->cur_cmd, timeout_ms,
				(unsigned int)SDIOx->PRESENT_STATE);
			return -EIO;
		}

		/* See SDH_WaitCmdLineIdle(). */
		if (SDHC_WAIT_SPIN_MS_THRESHOLD != 0 && elapsed >= SDHC_WAIT_SPIN_MS_THRESHOLD) {
			k_sleep(K_MSEC(1));
		}

		if (sdhc_rtl87x3g_card_removed(dev)) {
			return -ENODEV;
		}
	}

	return 0;
}

static int SDH_CheckCmd(SDIO_TypeDef *SDIOx, uint32_t cmd)
{
	if ((SDIO_GetResponse(SDIOx, SDIO_RSP2) & 0xFF) != cmd) {
		return -EIO;
	}

	return 0;
}

#define SDHC_ADMA2_DESC_MAX             128  /* max 254 blocks * 512B / 1KB = 127, +1 for alignment */

static int SDH_DataConfig(SDIO_TypeDef *SDIOx, T_SDH_DATA_CFG *p_sdh_data)
{
	SDIOID_Typedef sdio_id = SDIO_ID_GET(SDIOx);
	uint32_t total_bytes = (uint32_t)p_sdh_data->blk_count * p_sdh_data->blk_size;
	uint32_t remaining = total_bytes;
	uint32_t cur_addr = p_sdh_data->buf;
	uint16_t desc_idx = 0;

	if (sdh_prop[sdio_id].SDIO_ADMA2_DescTab == NULL) {
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab = malloc(SDHC_ADMA2_DESC_MAX  * sizeof(SDIO_ADMA2TypeDef));
		if (sdh_prop[sdio_id].SDIO_ADMA2_DescTab == NULL) {
			LOG_ERR("SDH_DataConfig malloc fail");
			return -EIO;
		}
	}

	while (remaining > 0)
	{
		if (desc_idx >= SDHC_ADMA2_DESC_MAX)
		{
			return -EIO;
		}

		/* bytes until the next 1KB boundary */
		uint32_t next_boundary = (cur_addr + 0x400u) & ~0x3FFu;
		uint32_t chunk = next_boundary - cur_addr;
		if (chunk > remaining)
		{
			chunk = remaining;
		}

		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Address = cur_addr;
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Length = (uint16_t)chunk;
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Attribute.SDIO_Valid = 1;
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Attribute.SDIO_End   = 0;
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Attribute.SDIO_Int   = 0;
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Attribute.SDIO_Act1  = 0;
		sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx].SDIO_Attribute.SDIO_Act2  = 1;

		cur_addr  += chunk;
		remaining -= chunk;
		desc_idx++;
	}

	sdh_prop[sdio_id].SDIO_ADMA2_DescTab[desc_idx - 1].SDIO_Attribute.SDIO_End = 1;

	SDIO_DataInitTypeDef SDIO_DataInitStruct;

	SDIO_DataStructInit(&SDIO_DataInitStruct);
	SDIO_DataInitStruct.SDIO_Address = (uint32_t)sdh_prop[sdio_id].SDIO_ADMA2_DescTab;
	SDIO_DataInitStruct.SDIO_BlockCount = p_sdh_data->blk_count;
	SDIO_DataInitStruct.SDIO_BlockSize = p_sdh_data->blk_size;
	SDIO_DataInitStruct.SDIO_TransferDir =
		(p_sdh_data->is_read_dir) ? SDIO_TransferDir_READ : SDIO_TransferDir_WRITE;
	SDIO_DataInitStruct.SDIO_DMAEn = ENABLE;
	SDIO_DataInitStruct.SDIO_AutoCMD12En =
		(p_sdh_data->cmd12_auto_enable) ? SDIO_AUTO_CMD12_EN : 0x00;

	__DSB();
	SDIO_DataConfig(SDIOx, &SDIO_DataInitStruct);
	return 0;
}

static int SDH_BusDelaySel(SDIO_TypeDef *SDIOx, uint32_t bus_wide, uint8_t bus_delay)
{
	if (bus_delay <= 0xF) {
		SDIO_BusDelaySel(SDIOx, bus_wide, bus_delay);
	} else {
		return -EIO;
	}

	return 0;
}

static int sdhc_rtl87x3g_detect_arm(const struct device *dev, bool inserted);

typedef union {
	uint32_t d32;
	struct {
		uint32_t AcessMode: 4;
		uint32_t CommandSystem: 4;
		uint32_t DriveStrength: 4;
		uint32_t PowerLimit: 4;
		uint32_t RsvdForGroup5: 4;
		uint32_t RsvdForGroup6: 4;
		uint32_t Rsvd: 7;
		uint32_t Mode: 1;
	} b;
} T_CMD6_ARG;

/* Recover after a transfer error: SW-reset the faulted CMD/DAT line, CMD12 to
 * abort, confirm idle. Error bits come from sdio_err_status (latched by ISR).
 */
static int sdhc_rtl87x3g_err_recovery(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint16_t err_status = data->sdio_err_status;
	uint32_t retry;
	int ret = 0;

	/* disable error interrupt signal */
	SDIO_ErrrorINTConfig(sdio_base, SDIO_INT_ALL_ERR, DISABLE);

	if (err_status == 0) {
		goto exit_recovery;
	}

	if (err_status & 0xf) { /* CMD-line error bits (0-3) */
		sdio_base->SW_RESET |= SW_RST_FOR_CMD_LINE_MASK;
		retry = 0xFFFF;
		while ((sdio_base->SW_RESET & SW_RST_FOR_CMD_LINE_MASK) && retry--) {
		}
		if (retry == 0) {
			ret = -EIO;
			LOG_ERR("SDHC err recovery: CMD line SW-reset timeout");
			goto exit_recovery;
		}
	}

	if (err_status & 0x70) { /* DAT-line error bits (4-6) */
		sdio_base->SW_RESET |= SW_RST_FOR_DAT_LINE_MASK;
		retry = 0xFFFF;
		while ((sdio_base->SW_RESET & SW_RST_FOR_DAT_LINE_MASK) && retry--) {
		}
		if (retry == 0) {
			ret = -EIO;
			LOG_ERR("SDHC err recovery: DAT line SW-reset timeout");
			goto exit_recovery;
		}
	}

	data->sdio_err_status = 0;

	SDIO_CmdInitTypeDef SDIO_CmdInitStructure;

	SDIO_CmdInitStructure.SDIO_Argument     = 0;
	SDIO_CmdInitStructure.SDIO_CmdIndex     = 12;  /* STOP_TRANSMISSION */
	SDIO_CmdInitStructure.SDIO_CmdType      = NORMAL;
	SDIO_CmdInitStructure.SDIO_DataPresent  = 0;
	SDIO_CmdInitStructure.SDIO_CmdIdxCheck  = ENABLE;
	SDIO_CmdInitStructure.SDIO_CmdCrcCheck  = ENABLE;
	SDIO_CmdInitStructure.SDIO_ResponseType = RSP_LEN_48;
	SDIO_SendCommand(sdio_base, &SDIO_CmdInitStructure);

	retry = 385000UL * 20;
	while ((sdio_base->PRESENT_STATE &
		(COMMAND_INHIBIT_DAT_MASK | COMMAND_INHIBIT_CMD_MASK)) && retry--) {
	}
	if (retry == 0) {
		ret = -EIO;
		LOG_ERR("SDHC err recovery: CMD12 inhibit-clear timeout");
		goto exit_recovery;
	}

	if (data->sdio_err_status & 0x1f) {
		ret = -EIO;
		LOG_ERR("SDHC err recovery: residual error 0x%x after CMD12",
			data->sdio_err_status);
		goto exit_recovery;
	}

exit_recovery:
	if (!sdhc_rtl87x3g_card_removed(dev)) {
		k_busy_wait(100); /* need more than 40us for the card to settle */

		if ((sdio_base->PRESENT_STATE & DAT3_0_LINE_SIGNAL_LEVEL_MASK) !=
		    DAT3_0_LINE_SIGNAL_LEVEL_MASK) {
			ret = -EIO;
			LOG_ERR("SDHC err recovery: DAT[3:0] not idle after CMD12");
		}
	}

	data->sdio_err_status = 0;

	/* enable error interrupt signal */
	SDIO_ErrrorINTConfig(sdio_base, SDIO_INT_ALL_ERR, ENABLE);
	return ret;
}

/* Silence the card interrupt from interrupt context. It is level driven and the
 * card holds it until the consumer clears it, so without this the interrupt
 * re-enters and the work item below never gets to run.
 */
static void sdhc_rtl87x3g_sdio_int_mask(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	struct sdhc_rtl87x3g_data *data = dev->data;

	data->sdio_int_masked = true;

	if (data->bus_width == 4) {
		if (cfg->int_gpio.port != NULL) {
			gpio_pin_interrupt_configure(cfg->int_gpio.port, cfg->int_gpio.pin,
						     GPIO_INT_DISABLE);
		}
	} else if (data->initialized) {
		SDIO_INTConfig(sdio_base, SDIO_INT_CARD, DISABLE);
		SDIO_INTStatusConfig(sdio_base, SDIO_INT_CARD, DISABLE);
		SDIO_ClearINTPendingBit(sdio_base, SDIO_INT_CARD);
	}
}

/* Publish an SDIO card interrupt, deferred like a detect event. */
static void sdhc_rtl87x3g_sdio_report(const struct device *dev)
{
	struct sdhc_rtl87x3g_data *data = dev->data;

	sdhc_rtl87x3g_sdio_int_mask(dev);

	k_work_submit(&data->sdio_work);
}

/* Hand the card interrupt to the consumer from thread context, like a plug
 * event. It stays masked until the next command completes: servicing the card
 * is what releases the line, so re-arming any earlier would re-enter at once.
 */
static void sdhc_rtl87x3g_sdio_work_handler(struct k_work *work)
{
	struct sdhc_rtl87x3g_data *data = CONTAINER_OF(work, struct sdhc_rtl87x3g_data, sdio_work);
	const struct device *dev = data->dev;

	if (data->cb && data->sdio_int_en) {
		data->cb(dev, SDHC_INT_SDIO, data->user_data);
	}
}

static void sdio_int_gpio_cb_func(const struct device *dev_in, struct gpio_callback *gpio_cb,
				  uint32_t pins)
{
	struct sdhc_rtl87x3g_data *data =
		CONTAINER_OF(gpio_cb, struct sdhc_rtl87x3g_data, int_gpio_cb);

	ARG_UNUSED(dev_in);
	ARG_UNUSED(pins);

	sdhc_rtl87x3g_sdio_report(data->dev);
}

static int sdhc_rtl87x3g_enable_interrupt_pin(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	int ret;

	if (config->int_gpio.port == NULL) {
		return -ENOTSUP;
	}

	ret = gpio_pin_configure(config->int_gpio.port, config->int_gpio.pin,
				 (config->int_gpio.dt_flags | GPIO_INPUT | GPIO_PULL_UP));
	if (ret < 0) {
		return ret;
	}

	return gpio_pin_interrupt_configure(config->int_gpio.port, config->int_gpio.pin,
					    GPIO_INT_LEVEL_LOW);
}

static int sdhc_rtl87x3g_release_interrupt_pin(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	int ret;

	if (config->int_gpio.port == NULL) {
		return 0;
	}

	ret = gpio_pin_configure(config->int_gpio.port, config->int_gpio.pin, GPIO_DISCONNECTED);
	if (ret < 0) {
		return ret;
	}

	return gpio_pin_interrupt_configure(config->int_gpio.port, config->int_gpio.pin,
					    GPIO_INT_DISABLE);
}

/* Route the card interrupt the way the current bus width detects it: the int gpio
 * on a 4-bit bus, DAT1 on a 1-bit one. Idempotent, so just call it again.
 */
static int sdhc_rtl87x3g_sdio_int_sync(const struct device *dev, const char *who)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	struct sdhc_rtl87x3g_data *data = dev->data;
	bool armed = data->sdio_int_en && !data->sdio_int_masked;
	bool on_gpio = armed && data->bus_width == 4;
	bool on_dat1 = armed && data->bus_width == 1;
	int ret;

	/* Writing these with the clock gated hangs the bus, so an interrupt armed
	 * before bring-up waits for driver_init() to call this again.
	 */
	if (data->initialized) {
		SDIO_ClearINTPendingBit(sdio_base, SDIO_INT_CARD);
		SDIO_INTStatusConfig(sdio_base, SDIO_INT_CARD, on_dat1 ? ENABLE : DISABLE);
		SDIO_INTConfig(sdio_base, SDIO_INT_CARD, on_dat1 ? ENABLE : DISABLE);
	}

	if (on_gpio) {
		ret = sdhc_rtl87x3g_enable_interrupt_pin(dev);
		if (ret < 0) {
			LOG_ERR("%s: cannot arm the card interrupt on a 4 bit bus (%d)", who, ret);
		}

		return ret;
	}

	ret = sdhc_rtl87x3g_release_interrupt_pin(dev);
	if (ret < 0) {
		return ret;
	}

	/* Hands D1 back to DAT1; boards without this state keep the pads they have. */
	ret = sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_INTERRUPT, who);

	return (ret == -ENOENT) ? 0 : ret;
}

/* Read card presence off the detect pin. Side-effect free: data->card_present is
 * owned by the detect work handler.
 */
static int sdhc_rtl87x3g_detect_read(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	int present;

	present = gpio_pin_get_dt(&config->detect_gpio);

	if (present < 0) {
		LOG_ERR("Failed to read detect gpio (%d)", present);
		return present;
	}

	return present ? 1 : 0;
}

static bool sdhc_rtl87x3g_detect_available(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;

	return config->detect_gpio.port != NULL;
}

static bool sdhc_rtl87x3g_card_removed(const struct device *dev)
{
	int val;

	/* No detect pin: removal is unsupported, so never fail a transfer for it. */
	if (!sdhc_rtl87x3g_detect_available(dev)) {
		return false;
	}

	val = sdhc_rtl87x3g_detect_read(dev);
	if (val < 0) {
		return true;
	}

	return val != 1;
}

static int sdhc_rtl87x3g_detect_arm(const struct device *dev, bool inserted)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	int ret;

	ret = gpio_pin_interrupt_configure(config->detect_gpio.port, config->detect_gpio.pin,
					   inserted ? GPIO_INT_LEVEL_INACTIVE
						    : GPIO_INT_LEVEL_ACTIVE);

	return ret;
}

/* Put the source clock and sampling delay back on the pinned enumeration pair.
 * Identification always runs on it, whether or not a tuned delay is on hand.
 */
static void sdhc_rtl87x3g_tuning_unclaim_src(const struct device *dev)
{
	struct sdhc_rtl87x3g_data *data = dev->data;

	data->src_follows_bus = false;
	data->bus_delay = SDHC_BUS_DELAY_DEFAULT;
}

/* The tuned delay belongs to the card it was measured on, so drop it on removal
 * and let the next card tune from scratch.
 */
static void sdhc_rtl87x3g_tuning_invalidate(const struct device *dev)
{
	struct sdhc_rtl87x3g_data *data = dev->data;

	data->tuned = false;
	sdhc_rtl87x3g_tuning_unclaim_src(dev);
}

/* Publish one card presence transition to the consumer. */
static void sdhc_rtl87x3g_detect_report(const struct device *dev, bool present)
{
	struct sdhc_rtl87x3g_data *data = dev->data;
	int source = present ? SDHC_INT_INSERTED : SDHC_INT_REMOVED;

	if (!present) {
		sdhc_rtl87x3g_tuning_invalidate(dev);
	}

	data->card_present = present;

	LOG_WRN("SD card %s", present ? "inserted" : "removed");

	if (data->cb && (data->detect_sources & source)) {
		data->cb(dev, source, data->user_data);
	}
}

/* Re-arm the detect pin for the opposite transition and report the plug event.
 * Deferred to a work item: arming busy waits on a debounced pin.
 */
static void sdhc_rtl87x3g_detect_work_handler(struct k_work *work)
{
	struct sdhc_rtl87x3g_data *data = CONTAINER_OF(work, struct sdhc_rtl87x3g_data, detect_work);
	const struct device *dev = data->dev;
	bool was_present = data->card_present;
	int val;

	val = sdhc_rtl87x3g_detect_read(dev);
	if (val < 0) {
		/* The gpio callback disabled the pin, re-arm for the last known
		 * state rather than going deaf for good.
		 */
		sdhc_rtl87x3g_detect_arm(dev, was_present);
		return;
	}

	/* Reading an SDIO register with the clock gated hangs the bus, and
	 * data->initialized tracks clock_control_on().
	 */
	if (data->initialized) {
		if (k_mutex_lock(&data->s_request_mutex, K_MSEC(50)) == 0) {
			sdhc_rtl87x3g_reset(dev);
			k_mutex_unlock(&data->s_request_mutex);
		}
	}

	/* Also re-enables the pin that the gpio callback disabled. */
	sdhc_rtl87x3g_detect_arm(dev, val == 1);

	/* Back at the level we started from means the line changed twice: a swap
	 * while this was queued, so replay the transition the consumer missed.
	 */
	if (was_present == (val == 1)) {
		sdhc_rtl87x3g_detect_report(dev, !was_present);
	}

	sdhc_rtl87x3g_detect_report(dev, val == 1);
}

static void sdhc_detect_gpio_cb_func(const struct device *port, struct gpio_callback *gpio_cb,
				     uint32_t pins)
{
	struct sdhc_rtl87x3g_data *data =
		CONTAINER_OF(gpio_cb, struct sdhc_rtl87x3g_data, detect_gpio_cb);
	const struct sdhc_rtl87x3g_config *config = data->dev->config;

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	/* Level triggered (the only kind that wakes this SoC from DLPS), so
	 * silence the line here or the interrupt re-enters immediately.
	 */
	gpio_pin_interrupt_configure(config->detect_gpio.port, config->detect_gpio.pin,
				     GPIO_INT_DISABLE);

	k_work_submit(&data->detect_work);
}

static int sdhc_rtl87x3g_enable_detect_interrupt(const struct device *dev, int sources)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	int prev;
	int val;
	int ret;

	if (config->detect_gpio.port == NULL) {
		LOG_ERR("Card detect interrupt requires detect-gpios, this board's card is "
			"fixed and must not be removed");
		return -ENOTSUP;
	}

	val = sdhc_rtl87x3g_detect_read(dev);
	if (val < 0) {
		return val;
	}

	data->card_present = (val == 1);
	prev = data->detect_sources;
	data->detect_sources = sources & (SDHC_INT_INSERTED | SDHC_INT_REMOVED);

	ret = sdhc_rtl87x3g_detect_arm(dev, data->card_present);
	if (ret < 0) {
		LOG_ERR("Failed to enable detect gpio interrupt (%d)", ret);
		data->detect_sources = prev;
		return ret;
	}

	return 0;
}

static int sdhc_rtl87x3g_disable_detect_interrupt(const struct device *dev, int sources)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	int ret;

	if (config->detect_gpio.port == NULL) {
		LOG_ERR("Card detect interrupt requires detect-gpios");
		return -ENOTSUP;
	}

	data->detect_sources &= ~(sources & (SDHC_INT_INSERTED | SDHC_INT_REMOVED));

	if (data->detect_sources != 0) {
		/* The other detect source is still in use, keep the gpio armed. */
		return 0;
	}

	ret = gpio_pin_interrupt_configure(config->detect_gpio.port, config->detect_gpio.pin,
					   GPIO_INT_DISABLE);
	if (ret < 0) {
		LOG_ERR("Failed to disable detect gpio interrupt (%d)", ret);
		return ret;
	}

	return 0;
}

static int sdhc_rtl87x3g_send_wait_cmd(const struct device *dev, T_SDH_CMD_CFG *sdh_cmd, uint32_t timeout_ms)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	int ret;

	SDH_SendCommand(sdio_base, sdh_cmd);
	ret = SDH_WaitCmdLineIdle(dev, timeout_ms);
	if (ret == -ENODEV) {
		return -ENODEV;
	}
	if (ret) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int sdhc_rtl87x3g_send_wait_cmd_data(const struct device *dev, T_SDH_CMD_CFG *sdh_cmd, uint32_t timeout_ms)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	int ret;

	SDH_SendCommand(sdio_base, sdh_cmd);
	ret = SDH_WaitCmdDatComplete(dev, timeout_ms);
	if (ret == -ENODEV) {
		return -ENODEV;
	}
	if (ret) {
		return -ETIMEDOUT;
	}

	return 0;
}

static int sdhc_rtl87x3g_send_wait_check_cmd(const struct device *dev, T_SDH_CMD_CFG *sdh_cmd, uint32_t timeout_ms)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	int ret = 0;

	ret = sdhc_rtl87x3g_send_wait_cmd(dev, sdh_cmd, timeout_ms);
	if (ret) {
		return ret;
	}

	ret = SDH_CheckCmd(sdio_base, sdh_cmd->cmd);
	if (ret) {
		return -EIO;
	}

	return 0;
}

/* Switch the SDIO source clock to PLL1 100MHz. */
static void sdhc_rtl87x3g_set_src_pll1_100m(SDIO_TypeDef *sdio_base,
					    struct sdhc_rtl87x3g_data *data)
{
	CLKRequestType clk_type = (sdio_base == SDIO0) ? CLOCK_SDIO0 : CLOCK_SDIO1;

	uint32_t actual_mhz = 0;

	clk_register_pre_hook(clk_type, 200);
	RCC_SDIOClockConfig(sdio_base, SDIO_CLOCK_SOURCE_PLL1, SDIO_CLK_DIV_2);
	clk_register_post_hook(clk_type, 200, &actual_mhz);
	data->src_clock = actual_mhz / 2 * 1000000;
}

/* Switch the SDIO source clock to the fixed 40MHz source. */
static void sdhc_rtl87x3g_set_src_40m(SDIO_TypeDef *sdio_base, struct sdhc_rtl87x3g_data *data,
				      uint16_t post_mhz)
{
	CLKRequestType clk_type = (sdio_base == SDIO0) ? CLOCK_SDIO0 : CLOCK_SDIO1;

	uint32_t actual_mhz = 0;

	clk_register_pre_hook(clk_type, 40);
	RCC_SDIOClockConfig(sdio_base, SDIO_CLOCK_SOURCE_40MHZ, SDIO_CLK_DIV_1);
	clk_register_post_hook(clk_type, post_mhz, &actual_mhz);

	/* post_mhz 0 drops the request and the hook reports 0 back, but the mux is
	 * on the 40MHz source either way.
	 */
	data->src_clock = (post_mhz == 0) ? SDHC_SRC_CLOCK_40M : actual_mhz * 1000000;
}

/* Re-derive the divider so the bus clock stays as close as possible to its
 * previous value (bus = src / (2 * div)).
 */
static void sdhc_rtl87x3g_reselect_bus_clock(SDIO_TypeDef *sdio_base,
					     struct sdhc_rtl87x3g_data *data, const char *who)
{
	uint32_t prev_bus_clock = data->bus_clock;
	uint32_t best_diff = UINT32_MAX;
	int div_idx = ARRAY_SIZE(div_values) - 1;

	for (int i = 0; prev_bus_clock != 0 && i < (int)ARRAY_SIZE(div_values); i++) {
		uint32_t cand = data->src_clock / (div_values[i] << 1);
		uint32_t diff = (cand > prev_bus_clock) ? cand - prev_bus_clock
							: prev_bus_clock - cand;

		if (diff < best_diff) {
			best_diff = diff;
			div_idx = i;
		}
	}

	SDIO_SetClock(sdio_base, div_params[div_idx]);
	data->bus_clock = (uint32_t)(data->src_clock / (div_values[div_idx] << 1));

	if (data->bus_clock != prev_bus_clock) {
		LOG_INF("bus clk %u -> %u Hz, div %u, delay %u (%s)", prev_bus_clock,
			data->bus_clock, div_values[div_idx], data->bus_delay, who);
	}
}

/* PLL1 divides down to the high bus clocks, 40MHz is cheaper for the low ones. */
static uint32_t sdhc_rtl87x3g_src_clock_for(uint32_t bus_clock)
{
	return (bus_clock > SDHC_SRC_CLOCK_PLL1_MIN_BUS) ? SDHC_SRC_CLOCK_100M
							 : SDHC_SRC_CLOCK_40M;
}

/* Request want_src from the clock driver, without touching the controller.
 * want_src 0 drops the request, for a bus that is going away.
 */
static void sdhc_rtl87x3g_request_src_clock(const struct device *dev, uint32_t want_src,
					    const char *who)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint32_t prev_src_clock = data->src_clock;
	bool prev_requested = data->src_requested;

	if (want_src == SDHC_SRC_CLOCK_100M) {
		sdhc_rtl87x3g_set_src_pll1_100m(sdio_base, data);
	} else {
		sdhc_rtl87x3g_set_src_40m(sdio_base, data, want_src == 0 ? 0 : 40);
	}

	data->src_requested = (want_src != 0);

	if (data->src_clock != prev_src_clock || data->src_requested != prev_requested) {
		LOG_INF("src clk %u -> %u Hz%s, delay %u (%s)", prev_src_clock, data->src_clock,
			data->src_requested ? "" : " (request dropped)", data->bus_delay, who);
	}
}

/* Move the controller onto want_src, keeping the bus clock as close as possible
 * to its current value.
 */
static void sdhc_rtl87x3g_apply_src_clock(const struct device *dev, uint32_t want_src,
					  const char *who)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;

	/* src_clock alone cannot decide this: a dropped request leaves it on 40MHz. */
	if (want_src == 0 ? !data->src_requested
			  : (data->src_requested && data->src_clock == want_src)) {
		return;
	}

	/* Switching the source under a running bus clock hangs the bus. Touching
	 * the controller at all needs the peripheral clock, so before
	 * driver_init() only the source itself gets requested.
	 */
	if (data->initialized) {
		SDH_ClockCmd(sdio_base, DISABLE);
	}

	sdhc_rtl87x3g_request_src_clock(dev, want_src, who);

	/* The divider is relative to the source. The bus stays gated: every caller
	 * sits outside a transaction, and do_transaction() un-gates on its own.
	 */
	if (data->initialized && want_src != 0) {
		sdhc_rtl87x3g_reselect_bus_clock(sdio_base, data, who);
	}
}

static int sdhc_rtl87x3g_do_transaction(const struct device *dev, struct sdhc_command *cmd,
					struct sdhc_data *data)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *dev_data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	int ret = 0;
	bool blk_io;
	T_SDH_DATA_CFG sdh_data;
	T_SDH_CMD_CFG sdh_cmd;

	/* The bus needs D1 back for the command, and a report queued now would
	 * race the clock being gated below.
	 */
	if (dev_data->sdio_int_en) {
		dev_data->sdio_int_masked = true;
		(void)sdhc_rtl87x3g_sdio_int_sync(dev, "cmd-start");
	}

	/* Clear any error latched by a previous transaction. */
	dev_data->sdio_err_status = 0;
	dev_data->recovery_failed = false;

	SDH_ClockCmd(sdio_base, ENABLE);
	ret = SDH_WaitCmdLineIdle(dev, cmd->timeout_ms);
	if (ret == -ENODEV) {
		goto recover;
	}
	if (ret) {
		ret = -ETIMEDOUT;
		goto recover;
	}

	sdh_cmd.cmd = cmd->opcode;
	sdh_cmd.argument = cmd->arg;
	sdh_cmd.with_data = data != NULL;

	/* Record the in-flight command for logging. */
	dev_data->cur_cmd = cmd->opcode;

	switch (cmd->opcode) {
	case SD_GO_IDLE_STATE:
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = DISABLE;
		sdh_cmd.resp_len = SD_RESP_NO;

		if (sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms)) {
			ret = -ETIMEDOUT;
		}

		break;
	case SD_SEND_IF_COND:
		if (sdh_cmd.argument != 0) {
			sdh_cmd.cmd_idx_check = ENABLE;
			sdh_cmd.cmd_crc_check = ENABLE;
			sdh_cmd.resp_len = SD_RSP_LEN_48;

			ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
			if (ret) {
				break;
			}

			cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
			break;
		} else {
			sdh_data.is_read_dir = true;
			sdh_data.buf = (uint32_t)data->data;
			sdh_data.blk_size = data->block_size;
			sdh_data.blk_count = data->blocks;
			sdh_data.cmd12_auto_enable = true;

			sdh_cmd.cmd_idx_check = ENABLE;
			sdh_cmd.cmd_crc_check = ENABLE;
			sdh_cmd.resp_len = SD_RSP_LEN_48;

			if (SDH_DataConfig(sdio_base, &sdh_data)) {
				ret = -EIO;
				break;
			}

			if (sdhc_rtl87x3g_send_wait_cmd_data(dev, &sdh_cmd, cmd->timeout_ms + data->timeout_ms)) {
				ret = -ETIMEDOUT;
			}

			break;
		}
	case MMC_SEND_OP_COND:
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = DISABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_VOL_SWITCH:
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = DISABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;
		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}
		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_APP_CMD:
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_SEND_STATUS:
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_SET_BLOCK_SIZE:
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_SEND_RELATIVE_ADDR:
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_APP_SEND_OP_COND:
		sdh_cmd.cmd = SD_APP_SEND_OP_COND;
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = DISABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SDIO_SEND_OP_COND:
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = DISABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		LOG_DBG("CMD5 rep 0x%x", cmd->response[0]);
		break;
	case SD_SELECT_CARD:
		if (sdh_cmd.argument != 0) {
			sdh_cmd.cmd_idx_check = ENABLE;
			sdh_cmd.cmd_crc_check = ENABLE;
			sdh_cmd.resp_len = SD_RSP_LEN_48_CHK_BUSY;

			ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
			if (ret) {
				break;
			}

			cmd->response[0] = SDIO_GetResponse(sdio_base, SDIO_RSP0);
		} else {
			sdh_cmd.cmd_idx_check = DISABLE;
			sdh_cmd.cmd_crc_check = DISABLE;
			sdh_cmd.resp_len = SD_RESP_NO;

			ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
			if (ret) {
				break;
			}
		}

		break;
	case SD_ALL_SEND_CID:
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = DISABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_136;

		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		cmd->response[1] = SDIO_GetResponse(sdio_base, SDH_RSP2);
		cmd->response[2] = SDIO_GetResponse(sdio_base, SDH_RSP4);
		cmd->response[3] = SDIO_GetResponse(sdio_base, SDH_RSP6);
		break;
	case SD_SEND_CSD:
		sdh_cmd.cmd_idx_check = DISABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_136;

		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		cmd->response[1] = SDIO_GetResponse(sdio_base, SDH_RSP2);
		cmd->response[2] = SDIO_GetResponse(sdio_base, SDH_RSP4);
		cmd->response[3] = SDIO_GetResponse(sdio_base, SDH_RSP6);

		int i = sizeof(cmd->response) / sizeof(cmd->response[0]) - 1;
		while (i) {
			cmd->response[i] = cmd->response[i] << 8;
			cmd->response[i] |= cmd->response[i - 1] >> 24;
			i--;
		}

		cmd->response[0] = (cmd->response[0] << 8) & 0xFFFFFF00;
		break;
	case SD_SWITCH:
		if (sdh_cmd.with_data) {
			sdh_data.is_read_dir = true;
			sdh_data.buf = (uint32_t)data->data;
			sdh_data.blk_size = data->block_size;
			sdh_data.blk_count = data->blocks;
			sdh_data.cmd12_auto_enable = true;

			sdh_cmd.cmd_idx_check = ENABLE;
			sdh_cmd.cmd_crc_check = ENABLE;
			sdh_cmd.resp_len = SD_RSP_LEN_48;

			if (SDH_DataConfig(sdio_base, &sdh_data)) {
				ret = -EIO;
				break;
			}

			if (sdhc_rtl87x3g_send_wait_cmd_data(dev, &sdh_cmd, cmd->timeout_ms + data->timeout_ms)) {
				ret = -ETIMEDOUT;
			}

			break;
		} else {
			if (sdh_cmd.with_data != true) {
				sdh_cmd.cmd_idx_check = ENABLE;
				sdh_cmd.cmd_crc_check = ENABLE;
				sdh_cmd.resp_len = SD_RSP_LEN_48;

				ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
				if (ret) {
					break;
				}

				uint32_t err_int_status = SDIO_GetAllErrINTStatus(sdio_base);
				if (err_int_status) {
					ret = -EIO;
					SDIO_ClearErrorINTPendingBit(sdio_base, SDIO_INT_ALL_ERR);
					break;
				}

				break;
			}
		}

	case SDIO_RW_DIRECT:
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		LOG_DBG("CMD52 rep 0x%x", cmd->response[0]);
		break;
	case SDIO_RW_EXTENDED:
		sdh_data.is_read_dir = (cmd->arg & BIT(SDIO_CMD_ARG_RW_SHIFT)) ? false : true;
		sdh_data.buf = (uint32_t)data->data;
		sdh_data.blk_size = data->block_size;
		sdh_data.blk_count = data->blocks;
		sdh_data.cmd12_auto_enable = false;

		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		if (SDH_DataConfig(sdio_base, &sdh_data)) {
			ret = -EIO;
			break;
		}

		if (sdhc_rtl87x3g_send_wait_cmd_data(dev, &sdh_cmd, cmd->timeout_ms + data->timeout_ms)) {
			ret = -ETIMEDOUT;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_APP_SEND_SCR:
	case SD_APP_SEND_NUM_WRITTEN_BLK:
		sdh_data.is_read_dir = true;
		sdh_data.buf = (uint32_t)data->data;
		sdh_data.blk_size = data->block_size;
		sdh_data.blk_count = data->blocks;
		sdh_data.cmd12_auto_enable = true;

		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		if (SDH_DataConfig(sdio_base, &sdh_data)) {
			ret = -EIO;
			break;
		}

		if (sdhc_rtl87x3g_send_wait_cmd_data(dev, &sdh_cmd, cmd->timeout_ms + data->timeout_ms)) {
			ret = -ETIMEDOUT;
		}

		SCB_InvalidateDCache_by_Addr(data->data, data->blocks * data->block_size);

		break;
	case SD_READ_SINGLE_BLOCK:
	case SD_READ_MULTIPLE_BLOCK:
		sdh_data.is_read_dir = true;
		sdh_data.buf = (uint32_t)data->data;
		sdh_data.blk_size = data->block_size;
		sdh_data.blk_count = data->blocks;
		sdh_data.cmd12_auto_enable = true;

		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		if (SDH_DataConfig(sdio_base, &sdh_data)) {
			ret = -EIO;
			break;
		}

		if (sdhc_rtl87x3g_send_wait_cmd_data(dev, &sdh_cmd, cmd->timeout_ms + data->timeout_ms)) {
			ret = -ETIMEDOUT;
		}

		SCB_InvalidateDCache_by_Addr(data->data, data->blocks * data->block_size);

		break;
	case SD_WRITE_SINGLE_BLOCK:
	case SD_WRITE_MULTIPLE_BLOCK:
		sdh_data.is_read_dir = false;
		sdh_data.buf = (uint32_t)data->data;
		sdh_data.blk_size = data->block_size;
		sdh_data.blk_count = data->blocks;
		sdh_data.cmd12_auto_enable = true;

		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		if (SDH_DataConfig(sdio_base, &sdh_data)) {
			ret = -EIO;
			break;
		}

		if (sdhc_rtl87x3g_send_wait_cmd_data(dev, &sdh_cmd, cmd->timeout_ms + data->timeout_ms)) {
			ret = -ETIMEDOUT;
		}

		if (SDIO_GetResponse(sdio_base, SDH_RSP0) & BIT26) {
			ret = -EIO;
		}
		break;
	case SD_ERASE_BLOCK_START: /* CMD32: SD erase range start */
	case SD_ERASE_BLOCK_END:   /* CMD33: SD erase range end */
	case 35: /* MMC ERASE_GROUP_START */
	case 36: /* MMC ERASE_GROUP_END */
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	case SD_ERASE_BLOCK_OPERATION: /* CMD38 ERASE: R1 only, don't HW-wait busy;
					* mmc_erase polls CMD13 so the long erase does
					* not tie up the CPU in a tight busy spin.
					*/
		sdh_cmd.cmd_idx_check = ENABLE;
		sdh_cmd.cmd_crc_check = ENABLE;
		sdh_cmd.resp_len = SD_RSP_LEN_48;

		ret = sdhc_rtl87x3g_send_wait_check_cmd(dev, &sdh_cmd, cmd->timeout_ms);
		if (ret) {
			break;
		}

		cmd->response[0] = SDIO_GetResponse(sdio_base, SDH_RSP0);
		break;
	default:
		ret = -ENOTSUP;
	}

recover:
	/* Recover on stall/timeout, or a data error on block R/W; tolerate a CRC
	 * on init reads (EXT_CSD/SCR) so a marginal card still gets recognized.
	 */
	blk_io = dev_data->cur_cmd == SD_READ_SINGLE_BLOCK ||
		dev_data->cur_cmd == SD_READ_MULTIPLE_BLOCK ||
		dev_data->cur_cmd == SD_WRITE_SINGLE_BLOCK ||
		dev_data->cur_cmd == SD_WRITE_MULTIPLE_BLOCK;

	if (dev_data->sdio_err_status != 0) {
		ret = -EIO;
	}

	if (ret != -ENODEV && !dev_data->tuning && data != NULL &&
	    ((ret != 0 && ret != -ENOTSUP) || (blk_io && dev_data->sdio_err_status != 0))) {
		if (ret == 0) {
			ret = -EIO;
		}
		/* Non-recoverable: stop retrying this command. */
		if (sdhc_rtl87x3g_err_recovery(dev) != 0) {
			dev_data->recovery_failed = true;
		}
	}

	/* This command is what serviced the card, so let the interrupt back in. */
	if (dev_data->sdio_int_en) {
		dev_data->sdio_int_masked = false;
		(void)sdhc_rtl87x3g_sdio_int_sync(dev, "cmd-done");
	}

	SDH_ClockCmd(sdio_base, DISABLE);

	return ret;
}

/* Enumeration runs pinned to PLL1 100MHz with SDHC_BUS_DELAY_DEFAULT, the pair
 * CMD1 used to switch to mid-enumeration. Once tuning has measured a delay it
 * only holds for the source it was measured on, so the source follows the bus.
 */
static uint32_t sdhc_rtl87x3g_want_src_clock(const struct device *dev, uint32_t bus_clock)
{
	struct sdhc_rtl87x3g_data *data = dev->data;

	return data->src_follows_bus ? sdhc_rtl87x3g_src_clock_for(bus_clock)
				     : SDHC_SRC_CLOCK_100M;
}

static int sdhc_rtl87x3g_set_clk_src(const struct device *dev, uint32_t clk)
{
	/* clk 0 gates the bus, so release the source clock request with it. */
	sdhc_rtl87x3g_apply_src_clock(dev, clk ? sdhc_rtl87x3g_want_src_clock(dev, clk) : 0,
				      clk ? "set-io" : "set-io-gate");

	return 0;
}

static int sdhc_rtl87x3g_driver_init(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	int ret;
	uint32_t time_out = SDIO_HOST_INIT_TIMEOUT;

	if (!data->initialized) {
		ret = clock_control_on(RTL87X3G_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid);

		if (ret != 0) {
			LOG_ERR("Error enabling SDHC clock");
			return ret;
		}

		SDIO_PinGroupConfig(sdio_base, cfg->pin_group);
		SDIO_DataPinConfig(data->bus_width == 1 ? SDIO_BusWide_1b : SDIO_BusWide_4b, ENABLE);
		SDIO_PinOutputCmd(ENABLE);

		if (sdhc_rtl87x3g_reset(dev)) {
			LOG_ERR("Fail to reset SDHC");
			return -EFAULT;
		}

		/* Enable internal clcok */
		SDIO_InternalClockCmd(sdio_base, ENABLE);
		time_out = SDIO_HOST_INIT_TIMEOUT;
		while (SDIO_GetInternalClockStatus(sdio_base) == RESET) {
			time_out--;
			if (time_out == 0) {
				LOG_ERR("Fail to enable SDHC internal clock");
				return -EFAULT;
			}
		}

		/* Initialize the SDIO host peripheral */
		SDIO_InitTypeDef SDIO_InitStructure;
		SDIO_StructInit(&SDIO_InitStructure);
		SDIO_InitStructure.SDIO_TimeOut = 0x0E;
		SDIO_InitStructure.SDIO_BusWide = SDIO_BusWide_1b;
		SDIO_InitStructure.SDIO_ClockDiv = SDIO_CLOCK_DIV_128;
		SDIO_Init(sdio_base, &SDIO_InitStructure);

		/* Enable SD bus power */
		SDIO_SetBusPower(sdio_base, SDIO_PowerState_ON);

		cfg->sd_irq_connect();

		SDH_PlugAndErrorIntConfig(sdio_base);

		SDH_ClockCmd(sdio_base, DISABLE);

		SDH_BusDelaySel(sdio_base, data->bus_width == 1 ? SDIO_BusWide_1b : SDIO_BusWide_4b, data->bus_delay);

		data->initialized = true;

		/* Now that the clock runs, apply a card interrupt a consumer
		 * enabled before bring-up.
		 */
		(void)sdhc_rtl87x3g_sdio_int_sync(dev, "init");
	}
	return 0;
}

/* Idempotent: a forced disk CTRL_DEINIT can follow the unmount's own one. */
static int sdhc_rtl87x3g_driver_deinit(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;

	if (data->initialized) {
		clock_control_off(RTL87X3G_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid);
		data->initialized = false;
	}

	return 0;
}

/*
 * Set SDHC io properties
 */
static int sdhc_rtl87x3g_set_io(const struct device *dev, struct sdhc_io *ios)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	struct sdhc_rtl87x3g_data *data = dev->data;
	uint8_t bus_width;
	uint16_t clk_div;
	int ret;

	LOG_DBG("SDHC I/O: dev: %s, bus width %d, clock %dHz, card power %s, voltage %s", dev->name,
		ios->bus_width, ios->clock, ios->power_mode == SDHC_POWER_ON ? "ON" : "OFF",
		ios->signal_voltage == SD_VOL_1_8_V ? "1.8V" : "3.3V");

	sdhc_rtl87x3g_set_clk_src(dev, ios->clock);

	/* Toggle card power supply */
	if ((data->power_mode != ios->power_mode)) {
		if (ios->power_mode == SDHC_POWER_OFF) {
			(void)sdhc_rtl87x3g_release_interrupt_pin(dev);
			sdhc_rtl87x3g_pwr_set(dev, 0, "bus-off");
			sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_BUS_OFF, "bus-off");

			/* The card re-identifies after this, so go back to the
			 * enumeration pair. A tuned delay is kept: the same card
			 * can pick it up again without sweeping.
			 */
			sdhc_rtl87x3g_tuning_unclaim_src(dev);
		} else if (ios->power_mode == SDHC_POWER_ON) {
			sdhc_rtl87x3g_pwr_set(dev, 1, "bus-on");
			sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_DEFAULT, "bus-on");
			(void)sdhc_rtl87x3g_sdio_int_sync(dev, "bus-on");
		}

		data->power_mode = ios->power_mode;
	}


	if (ios->clock) {
		ret = sdhc_rtl87x3g_driver_init(dev);
		if (ret) {
			LOG_ERR("SDHC host init fail");
			return ret;
		}

		/* Check for frequency boundaries supported by host */
		if (ios->clock > cfg->props.f_max || ios->clock < cfg->props.f_min) {
			LOG_ERR("SDHC host supports clock between %dHz to %dHz", cfg->props.f_min,
				cfg->props.f_max);
		}

		if (data->bus_clock != (uint32_t)ios->clock) {
			static int8_t clk_values_last =
				sizeof(div_values) / sizeof(div_values[0]) - 1;
			uint32_t prev_bus_clock = data->bus_clock;

			/* Try setting new clock */
			/* output clk is half of divided clk, so double the desired output clk */
			clk_div = data->src_clock / (ios->clock << 1);

			int8_t i;

			if (clk_div >= div_values[clk_values_last]) {
				SDIO_SetClock(sdio_base, div_params[clk_values_last]);

				data->bus_clock =
					(uint32_t)(data->src_clock / (div_values[clk_values_last]));

				i = clk_values_last - 1;
			} else {
				for (i = clk_values_last; i >= 0; i--) {
					if (div_values[i] < clk_div) {
						break;
					}
				}

				data->bus_clock =
					((uint32_t)((data->src_clock) / (div_values[i + 1]))) >> 1;

				if (data->bus_clock > ios->clock) {
					i++;
					data->bus_clock = data->bus_clock >> 1;
				}

				SDIO_SetClock(sdio_base, div_params[i + 1]);

				data->bus_clock =
					((uint32_t)((data->src_clock) / (div_values[i + 1]))) >> 1;
			}

			if (data->bus_clock != prev_bus_clock) {
				LOG_INF("bus clk %u -> %u Hz, div %u, src %u Hz, delay %u "
					"(set-io, asked %u Hz)",
					prev_bus_clock, data->bus_clock, div_values[i + 1],
					data->src_clock, data->bus_delay, (uint32_t)ios->clock);
			}
		}

		if (ios->bus_width) {
			/* Set bus width */
			switch (ios->bus_width) {
			case SDHC_BUS_WIDTH1BIT:
				bus_width = 1;
				break;
			case SDHC_BUS_WIDTH4BIT:
				bus_width = 4;
				break;
			default:
				return -ENOTSUP;
			}

			if (data->bus_width != bus_width) {
				SDIO_SetBusWide(sdio_base,
						bus_width == 1 ? SDIO_BusWide_1b : SDIO_BusWide_4b);

				LOG_DBG("Bus width set to %d bit", bus_width);

				data->bus_width = bus_width;

				/* The card interrupt is detected differently on
				 * each width, so re-route it.
				 */
				(void)sdhc_rtl87x3g_sdio_int_sync(dev, "bus-width");
			}
		}
	} else {
		if (data->bus_clock != 0) {
			LOG_INF("bus clk %u -> 0 Hz (set-io)", data->bus_clock);
		}

		sdhc_rtl87x3g_driver_deinit(dev);
		data->bus_clock = (uint32_t)ios->clock;
	}

	if (ios->timing) {
		/* Set I/O timing */
		if (data->timing != ios->timing) {
			switch (ios->timing) {
			case SDHC_TIMING_LEGACY:
			case SDHC_TIMING_HS:
				break;
			case SDHC_TIMING_SDR12:
			case SDHC_TIMING_SDR25:
			case SDHC_TIMING_DDR50:
			case SDHC_TIMING_DDR52:
			case SDHC_TIMING_SDR50:
			case SDHC_TIMING_HS400:
			case SDHC_TIMING_SDR104:
			case SDHC_TIMING_HS200:
			default:
				LOG_ERR("Timing mode not supported for this device");
				return -ENOTSUP;
				break;
			}

			LOG_DBG("Bus timing successfully changed to %d", ios->timing);
			data->timing = ios->timing;
		}
	}

	return 0;
}

/*
 * Send CMD or CMD/DATA via SDHC
 */
static int sdhc_rtl87x3g_request(const struct device *dev, struct sdhc_command *cmd,
				 struct sdhc_data *data)
{
	LOG_DBG("[%s] opcode=%d arg=0x%x data=0x%x", __func__, cmd->opcode, cmd->arg,
		(uint32_t)data);
	struct sdhc_rtl87x3g_data *dev_data = (struct sdhc_rtl87x3g_data *)dev->data;
	int retries = (int)(cmd->retries + 1);
	int ret = 0;

	if (cmd->opcode != SD_GO_IDLE_STATE && sdhc_rtl87x3g_card_removed(dev)) {
		return -ENODEV;
	}

	if (k_mutex_lock(&dev_data->s_request_mutex, K_MSEC(cmd->timeout_ms)) != 0) {
		return -ETIMEDOUT;
	}

	/* A transfer sleeps while waiting on the card, which lets the idle thread
	 * run, so hold DLPS off until the command is done.
	 */
	sdhc_rtl87x3g_dlps_block();

	do {
		ret = sdhc_rtl87x3g_do_transaction(dev, cmd, data);
		if (!ret) {
			break;
		}
		/* Recovery deemed the controller non-recoverable; stop retrying. */
		if (dev_data->recovery_failed) {
			break;
		}
		/* Card pulled mid-retry: further attempts can only fail, and
		 * they keep this mutex from the detect work handler.
		 */
		if (sdhc_rtl87x3g_card_removed(dev)) {
			ret = -ENODEV;
			break;
		}
	} while (--retries);

	if (ret) {
		LOG_ERR("SDHC send command %d error %d", cmd->opcode, ret);
	}

	sdhc_rtl87x3g_dlps_unblock();
	k_mutex_unlock(&dev_data->s_request_mutex);
	return ret;
}

/*
 * Reset SDHC controller
 */
static int sdhc_rtl87x3g_reset(const struct device *dev)
{
	LOG_DBG("[%s]", __func__);
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint32_t time_out = SDIO_HOST_INIT_TIMEOUT;

	SDIO_SoftwareReset(sdio_base);
	while (SDIO_GetSoftwareResetStatus(sdio_base) == SET) {
		time_out--;
		if (time_out == 0) {
			LOG_ERR("SDHC reset fail");
			return -EFAULT;
		}
	}

	return 0;
}

/*
 * Get card presence
 */
static int sdhc_rtl87x3g_get_card_present(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;

	if (cfg->detect_gpio.port == NULL) {
		/* No detect pin: removal is unsupported, so the card is always there. */
		return 1;
	}

	return sdhc_rtl87x3g_detect_read(dev);
}

/*
 * Return 0 if card is not busy, 1 if it is
 */
static int sdhc_rtl87x3g_card_busy(const struct device *dev)
{
	LOG_DBG("[%s]", __func__);
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint32_t status;

	if (!data->initialized) {
		return -EIO;
	}

	status = sdio_base->PRESENT_STATE;

	return (status & SDIO_FLAG_CMD_INHIBIT) || (status & SDIO_FLAG_CMD_DAT_INHIBIT);
}

/*
 * Get host properties
 */
static int sdhc_rtl87x3g_get_host_props(const struct device *dev, struct sdhc_host_props *props)
{
	LOG_DBG("[%s]", __func__);
	const struct sdhc_rtl87x3g_config *cfg = dev->config;

	memcpy(props, &cfg->props, sizeof(struct sdhc_host_props));
	return 0;
}

/* Hand the source clock over to the bus clock and settle on it, before either
 * sweeping delays or re-applying a tuned one. See sdhc_rtl87x3g_want_src_clock().
 */
static void sdhc_rtl87x3g_tuning_claim_src(const struct device *dev)
{
	struct sdhc_rtl87x3g_data *data = dev->data;

	data->src_follows_bus = true;

	sdhc_rtl87x3g_apply_src_clock(dev, sdhc_rtl87x3g_want_src_clock(dev, data->bus_clock),
				      "tuning");
}

/* Re-apply the delay a previous pass measured, for a card that stayed put across
 * a bus off. The source it was measured on comes back with it.
 */
static void sdhc_rtl87x3g_tuning_reapply(const struct device *dev, uint32_t sdh_bus_width)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;

	sdhc_rtl87x3g_tuning_claim_src(dev);

	data->bus_delay = data->tuned_bus_delay;
	SDH_BusDelaySel(sdio_base, sdh_bus_width, data->bus_delay);
}

/*
 * Tune with default speed
 */
void sdhc_rtl87x3g_ds_tuning(const struct device *dev, int try_ds_func(void *data), void *usr_data)
{
	LOG_DBG("[%s]", __func__);
	struct sdhc_rtl87x3g_data *data = dev->data;
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint32_t sdh_bus_width = data->bus_width == 1 ? SDIO_BusWide_1b : SDIO_BusWide_4b;
	int ret = 0;
	uint8_t bus_delay = 0;
	uint32_t err_int_status;

	if (data->tuned) {
		sdhc_rtl87x3g_tuning_reapply(dev, sdh_bus_width);

		return;
	}

	/* Tuning owns the sampling point from here on, so hand the source clock
	 * back to the bus clock before measuring the delay against it.
	 */
	sdhc_rtl87x3g_tuning_claim_src(dev);

	/* Gate off do_transaction's recovery for the probes below. */
	data->tuning = true;

	while (bus_delay <= 15) {
		SDH_BusDelaySel(sdio_base, sdh_bus_width, bus_delay);

		cfg->sd_irq_disable();
		if (try_ds_func) {
			ret = try_ds_func(usr_data);
		}
		err_int_status = SDIO_GetAllErrINTStatus(sdio_base);
		if (err_int_status) {
			ret = -EIO;
			/* Failures are expected; clear and try the next delay. */
			SDIO_ClearErrorINTPendingBit(sdio_base, SDIO_INT_ALL_ERR);
		}
		cfg->sd_irq_enable();
		if (ret == 0) {
			break;
		}

		bus_delay++;
	}

	data->tuning = false;

	/* SDH_BusDelaySel() would silently drop the out of range 16. */
	if (bus_delay > 15) {
		LOG_ERR("default speed tuning: no delay worked, falling back to 0");
		bus_delay = 0;
	}

	printk("default speed tuning: bus_delay = %d src_clock=%d bus_clock=%d\n", bus_delay, data->src_clock, data->bus_clock);

	SDH_BusDelaySel(sdio_base, sdh_bus_width, bus_delay);

	data->bus_delay = bus_delay;
	data->tuned_bus_delay = bus_delay;
}

/*
 * Tune with high speed
 */
void sdhc_rtl87x3g_hs_tuning(const struct device *dev, int try_hs_func(void *data), void *usr_data)
{
	LOG_DBG("[%s]", __func__);
	struct sdhc_rtl87x3g_data *data = dev->data;
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint32_t sdh_bus_width = data->bus_width == 1 ? SDIO_BusWide_1b : SDIO_BusWide_4b;
	int ret = 0;
	uint32_t err_int_status;
	uint8_t bus_delay = 0;
	uint8_t bus_delay_fail_cnt = 0;
	uint8_t delay_fail_cnt[16] = {0};
	uint16_t fail_cnt_all = 0;
	float select_delay = 0;
	uint8_t fail_min_delay = 0;
	uint8_t fail_max_delay = 0;
	uint8_t fail_min_delay_found = 0;

	if (data->tuned) {
		sdhc_rtl87x3g_tuning_reapply(dev, sdh_bus_width);

		return;
	}

	/* Tuning owns the sampling point from here on, so hand the source clock
	 * back to the bus clock before measuring the delay against it.
	 */
	sdhc_rtl87x3g_tuning_claim_src(dev);

	/* Gate off do_transaction's recovery for the probes below. */
	data->tuning = true;

	while (bus_delay <= 15) {
		SDH_BusDelaySel(sdio_base, sdh_bus_width, bus_delay);

		for (uint8_t i = 0; i < 10; i++) {
			cfg->sd_irq_disable();
			if (try_hs_func) {
				ret = try_hs_func(usr_data);
			}
			err_int_status = SDIO_GetAllErrINTStatus(sdio_base);
			if (err_int_status) {
				ret = -EIO;
				/* Failures are expected; clear and try the next delay. */
				SDIO_ClearErrorINTPendingBit(sdio_base, SDIO_INT_ALL_ERR);
			}
			cfg->sd_irq_enable();
			if (ret != 0) {
				bus_delay_fail_cnt++;
			}
		}

		delay_fail_cnt[bus_delay] = bus_delay_fail_cnt;
		fail_cnt_all = fail_cnt_all + bus_delay_fail_cnt;

		bus_delay++;
		bus_delay_fail_cnt = 0;
	}

	data->tuning = false;

	/* ROM printk mis-walks its va_list with many args, so print one per call. */
	printk("high speed tuning: fail_cnt_all %d, delay_fail_cnt:", fail_cnt_all);
	for (uint8_t delay = 0; delay <= 15; delay++) {
		printk(" %d", delay_fail_cnt[delay]);
	}
	printk("\n");

	/* No failure to move away from, and the average below would divide by 0. */
	if (fail_cnt_all == 0) {
		bus_delay = 8;
		goto apply;
	}

	for (uint8_t delay = 0; delay <= 15; delay++) {
		if (delay_fail_cnt[delay] != 0) {
			select_delay += delay * delay_fail_cnt[delay];

			if (!fail_min_delay_found) {
				fail_min_delay = delay;
				fail_min_delay_found = 1;
			}

			if (delay > fail_max_delay) {
				fail_max_delay = delay;
			}
		}
	}
	select_delay = select_delay / fail_cnt_all;

	bus_delay = round(select_delay);

	if (bus_delay < 5) {
		bus_delay += 5;
	} else {
		bus_delay -= 5;
	}

	/* Add handling for cases where failure delays occur multiple times, for example, failure
	 * delays from 0 to 11. */
	if (delay_fail_cnt[bus_delay] != 0) {
		if (fail_min_delay >= 5) {
			bus_delay = fail_min_delay - 5;
		} else if (fail_max_delay <= 10) {
			bus_delay = fail_max_delay + 5;
		} else {
			if (fail_min_delay < (15 - fail_max_delay)) {
				bus_delay = 15;
			} else {
				bus_delay = 0;
			}
		}
	}

apply:
	printk("high speed tuning: bus_delay = %d src_clock=%d bus_clock=%d\n", bus_delay, data->src_clock, data->bus_clock);

	SDH_BusDelaySel(sdio_base, sdh_bus_width, bus_delay);

	data->bus_delay = bus_delay;
	data->tuned_bus_delay = bus_delay;

	data->tuned = true;
}

/*
 * Change delay
 */
void sdhc_rtl87x3g_change_delay(const struct device *dev, uint8_t bus_width, uint8_t delay)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	uint32_t sdh_bus_width = bus_width == 1 ? SDIO_BusWide_1b : SDIO_BusWide_4b;

	SDH_BusDelaySel(sdio_base, sdh_bus_width, delay);
}

static int sdhc_rtl87x3g_disable_interrupt(const struct device *dev, int sources);

static int sdhc_rtl87x3g_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
					  int sources, void *user_data)
{
	LOG_DBG("[%s] line%d", __func__, __LINE__);
	struct sdhc_rtl87x3g_data *data = dev->data;
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	sdhc_interrupt_cb_t prev_cb = data->cb;
	void *prev_user_data = data->user_data;
	bool prev_sdio_int_en = data->sdio_int_en;
	int stale;
	int ret;

	if (sources & ~(SDHC_INT_SDIO | SDHC_INT_INSERTED | SDHC_INT_REMOVED)) {
		LOG_ERR("Enable interrupt fail. Only support SDHC_INT_SDIO, SDHC_INT_INSERTED and "
			"SDHC_INT_REMOVED");
		return -ENOTSUP;
	}

	if (sources == 0) {
		return -EINVAL;
	}

	if ((sources & SDHC_INT_SDIO) && data->bus_width == 4 && cfg->int_gpio.port == NULL) {
		LOG_ERR("Card interrupt on a 4 bit bus requires int-gpios");
		return -ENOTSUP;
	}

	stale = ((data->sdio_int_en ? SDHC_INT_SDIO : 0) | data->detect_sources) & ~sources;

	data->cb = callback;
	data->user_data = user_data;

	if ((sources & SDHC_INT_SDIO) && !data->sdio_int_en) {
		data->sdio_int_en = true;
		data->sdio_int_masked = false;

		ret = sdhc_rtl87x3g_sdio_int_sync(dev, "int-enable");
		if (ret) {
			LOG_ERR("Enable interrupt fail (%d)", ret);
			goto rollback;
		}
	}

	if (sources & (SDHC_INT_INSERTED | SDHC_INT_REMOVED)) {
		ret = sdhc_rtl87x3g_enable_detect_interrupt(dev, sources);
		if (ret) {
			goto rollback;
		}
	}

	if (stale != 0) {
		ret = sdhc_rtl87x3g_disable_interrupt(dev, stale);
		if (ret) {
			return ret;
		}
	}

	return 0;

rollback:
	data->cb = prev_cb;
	data->user_data = prev_user_data;

	if (data->sdio_int_en != prev_sdio_int_en) {
		data->sdio_int_en = prev_sdio_int_en;
		(void)sdhc_rtl87x3g_sdio_int_sync(dev, "int-enable-rollback");
	}

	return ret;
}

static int sdhc_rtl87x3g_disable_interrupt(const struct device *dev, int sources)
{
	LOG_DBG("[%s] line%d", __func__, __LINE__);
	struct sdhc_rtl87x3g_data *data = dev->data;
	int ret;

	if (sources & ~(SDHC_INT_SDIO | SDHC_INT_INSERTED | SDHC_INT_REMOVED)) {
		LOG_ERR("Disable interrupt fail. Only support SDHC_INT_SDIO, SDHC_INT_INSERTED and "
			"SDHC_INT_REMOVED");
		return -ENOTSUP;
	}

	if (sources == 0) {
		return -EINVAL;
	}

	if ((sources & SDHC_INT_SDIO) && data->sdio_int_en) {
		data->sdio_int_en = false;

		ret = sdhc_rtl87x3g_sdio_int_sync(dev, "int-disable");
		if (ret) {
			LOG_ERR("Disable interrupt fail (%d)", ret);
			return -EIO;
		}
	}

	if (sources & (SDHC_INT_INSERTED | SDHC_INT_REMOVED)) {
		ret = sdhc_rtl87x3g_disable_detect_interrupt(dev, sources);
		if (ret) {
			return ret;
		}
	}

	/* Only drop the callback once no interrupt source is left enabled. */
	if (!data->sdio_int_en && data->detect_sources == 0) {
		data->cb = NULL;
		data->user_data = NULL;
	}

	return 0;
}

/**
 * @brief SDHC interrupt handler
 *
 * All communication is handled by the hardware automatically,
 * so the isr just handles error status.
 */
static void sdio_rtl87x3g_isr(void *arg)
{
	LOG_DBG("[%s]", __func__);
	const struct device *dev = (const struct device *)arg;
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;

	uint16_t nor_int_status;
	uint16_t err_int_status;

	nor_int_status = SDIO_GetAllNorINTStatus(sdio_base);

	if (nor_int_status) {
		if (nor_int_status & BIT8) {
			/* Masks and clears the pending bit before queueing. */
			sdhc_rtl87x3g_sdio_report(dev);
		}
	}

	err_int_status = SDIO_GetAllErrINTStatus(sdio_base);
	if (err_int_status) {
		LOG_ERR("sdio_handler: err 0x%x on cmd %u, BUS_DLY_SEL=0x%x", err_int_status, data->cur_cmd, sdio_base->BUS_DLY_SEL);
		/* Latch for thread-context recovery before IrqErrIntCback clears it. */
		data->sdio_err_status = err_int_status;
		extern void SDIO_IrqErrIntCback(void *SDIOx, void *int_status);
		SDIO_IrqErrIntCback(sdio_base, &err_int_status);
	}
}

/*
 * Perform early system init for SDHC
 */
static int sdhc_rtl87x3g_init(const struct device *dev)
{
	const struct sdhc_rtl87x3g_config *cfg = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)cfg->sdio_base;
	int ret;

	LOG_DBG("[%s] %s initializing line%d", __func__, dev->name, __LINE__);

	data->pin_state = SDHC_PIN_STATE_UNSET;
	data->pwr_level = SDHC_PWR_LEVEL_UNSET;

	/* Set power GPIO high, so card starts powered */
	if (cfg->pwr_gpio.port) {
		ret = gpio_pin_configure_dt(&cfg->pwr_gpio, GPIO_OUTPUT_INACTIVE);

		if (ret) {
			LOG_ERR("Failed to configure SDHC power pins");
			return ret;
		}

		data->pwr_level = 0;
#ifdef CONFIG_SDHC_RTL87X3G_PIN_LOG
		DBG_DIRECT("[sdhc] pwr gpio configured inactive -> 0 (init)");
#endif
	}

	/* Pin configuration */
	RCC_SDIOClockConfig(sdio_base, SDIO_CLOCK_SOURCE_40MHZ, SDIO_CLK_DIV_1);
	ret = sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_BUS_OFF, "init");

	if (ret < 0) {
		ret = sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_DEFAULT, "init-fallback");
		if (ret < 0) {
			LOG_ERR("Failed to configure SDHC pins");
			return ret;
		}
		sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_INTERRUPT, "init-fallback");
	}

	data->dev = dev;

	if (cfg->int_gpio.port) {
		gpio_init_callback(&data->int_gpio_cb, sdio_int_gpio_cb_func,
				   BIT(cfg->int_gpio.pin));
		gpio_add_callback(cfg->int_gpio.port, &data->int_gpio_cb);
	}

	k_work_init(&data->sdio_work, sdhc_rtl87x3g_sdio_work_handler);

	/* Card detect pin, the controller itself cannot detect plug in/out */
	k_work_init(&data->detect_work, sdhc_rtl87x3g_detect_work_handler);

	if (cfg->detect_gpio.port) {
		/* dt_flags carries the active level, the pull and the
		 * RTL87X3G_GPIO_INPUT_DEBOUNCE_MS() hardware debounce.
		 */
		ret = gpio_pin_configure(cfg->detect_gpio.port, cfg->detect_gpio.pin,
					 cfg->detect_gpio.dt_flags | GPIO_INPUT);
		if (ret) {
			LOG_ERR("Failed to configure SDHC detect pin (%d)", ret);
			return ret;
		}

		gpio_init_callback(&data->detect_gpio_cb, sdhc_detect_gpio_cb_func,
				   BIT(cfg->detect_gpio.pin));
		ret = gpio_add_callback(cfg->detect_gpio.port, &data->detect_gpio_cb);
		if (ret) {
			LOG_ERR("Failed to add SDHC detect callback (%d)", ret);
			return ret;
		}

		ret = sdhc_rtl87x3g_detect_read(dev);
		if (ret < 0) {
			return ret;
		}
		data->card_present = (ret == 1);
		LOG_DBG("SD card %s at boot", data->card_present ? "present" : "absent");
	} else {
		/* No detect pin: the card is fixed for good. Pulling it is unsupported,
		 * nothing would tell the application when to re-mount the file system.
		 */
		LOG_WRN("%s has no detect-gpios, the card must not be removed", dev->name);
		data->card_present = true;
	}

	data->initialized = false;

	k_mutex_init(&data->s_request_mutex);

#ifdef CONFIG_PM_DEVICE
	/* The gate is shared by all instances, so register the check once. */
	static bool pm_check_registered;

	if (!pm_check_registered) {
		power_check_cb_register(sdhc_rtl87x3g_pm_check);
		pm_check_registered = true;
	}
#endif

	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int sdhc_rtl87x3g_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct sdhc_rtl87x3g_config *config = dev->config;
	struct sdhc_rtl87x3g_data *data = dev->data;
	SDIO_TypeDef *sdio_base = (SDIO_TypeDef *)config->sdio_base;
	int err;

	extern void SDIO_DLPSEnter(void *PeriReg, void *StoreBuf);
	extern void SDIO_DLPSExit(void *PeriReg, void *StoreBuf);

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
#ifdef CONFIG_SDHC_RTL87X3G_PIN_LOG
		DBG_DIRECT("[sdhc] suspend: pwr_mode %u init %u pin %s pwr %d", data->power_mode,
			   data->initialized, sdhc_pin_state_str(data->pin_state), data->pwr_level);
#endif
		if (data->initialized) {
			SDIO_DLPSEnter(sdio_base, &data->store_buf);
		}

		if (data->power_mode == SDHC_POWER_ON) {
			/* Move pins to sleep state */
			err = sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_SLEEP, "suspend");
			if ((err < 0) && (err != -ENOENT)) {
				return err;
			}
		}

		break;
	case PM_DEVICE_ACTION_RESUME:
#ifdef CONFIG_SDHC_RTL87X3G_PIN_LOG
		DBG_DIRECT("[sdhc] resume: pwr_mode %u init %u pin %s pwr %d", data->power_mode,
			   data->initialized, sdhc_pin_state_str(data->pin_state), data->pwr_level);
#endif
		if (data->initialized) {
			(void)clock_control_on(RTL87X3G_CLOCK_CONTROLLER,
						(clock_control_subsys_t)&config->clkid);

			/* Suspend dropped the request, so re-issue it. The divider
			 * needs no attention: SDIO_DLPSExit() below restores it.
			 */
			sdhc_rtl87x3g_request_src_clock(
				dev, sdhc_rtl87x3g_want_src_clock(dev, data->bus_clock), "resume");
		}

		if (data->power_mode == SDHC_POWER_ON) {
			/* Set pins to active state */
			err = sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_DEFAULT, "resume");
			if (err < 0) {
				return err;
			}

			if (!data->sdio_int_en) {
				sdhc_rtl87x3g_pinctrl_apply(dev, PINCTRL_STATE_INTERRUPT, "resume");
			}
		}

		if (data->initialized) {
			SDIO_DLPSExit(sdio_base, &data->store_buf);
		}

		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static const struct sdhc_driver_api sdhc_api = {
	.reset = sdhc_rtl87x3g_reset,
	.request = sdhc_rtl87x3g_request,
	.set_io = sdhc_rtl87x3g_set_io,
	.get_card_present = sdhc_rtl87x3g_get_card_present,
	.card_busy = sdhc_rtl87x3g_card_busy,
	.get_host_props = sdhc_rtl87x3g_get_host_props,
	.enable_interrupt = sdhc_rtl87x3g_enable_interrupt,
	.disable_interrupt = sdhc_rtl87x3g_disable_interrupt,
};

#define SDHC_RTL87X3G_INIT(n)                                                                      \
                                                                                                   \
	PINCTRL_DT_DEFINE(DT_DRV_INST(n));                                                         \
	static void sdio_rtl87x3g_irq_enable_##n(void)                                             \
	{                                                                                          \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static void sdio_rtl87x3g_irq_disable_##n(void)                                            \
	{                                                                                          \
		irq_disable(DT_INST_IRQN(n));                                                      \
	}                                                                                          \
	static void sdio_rtl87x3g_irq_connect_##n(void)                                            \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), sdio_rtl87x3g_isr,          \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
	static const struct sdhc_rtl87x3g_config sdhc_rtl87x3g_##n##_config = {                    \
		.sdio_base = (SDIO_TypeDef *)DT_INST_REG_ADDR(n),                                  \
		.clkid = DT_INST_CLOCKS_CELL(n, id),                                               \
		.sd_irq_connect = sdio_rtl87x3g_irq_connect_##n,                                   \
		.sd_irq_enable = sdio_rtl87x3g_irq_enable_##n,                                     \
		.sd_irq_disable = sdio_rtl87x3g_irq_disable_##n,                                   \
		.pin_group = DT_INST_PROP(n, pin_group),                                           \
		.pcfg = PINCTRL_DT_DEV_CONFIG_GET(DT_DRV_INST(n)),                                 \
		.pwr_gpio = GPIO_DT_SPEC_INST_GET_OR(n, pwr_gpios, {0}),                           \
		.int_gpio = GPIO_DT_SPEC_INST_GET_OR(n, int_gpios, {0}),                           \
		.detect_gpio = GPIO_DT_SPEC_INST_GET_OR(n, detect_gpios, {0}),                     \
		.props = {.is_spi = false,                                                         \
			  .f_max = DT_INST_PROP(n, max_bus_freq),                                  \
			  .f_min = DT_INST_PROP(n, min_bus_freq),                                  \
			  .max_current_330 = DT_INST_PROP(n, max_current_330),                     \
			  .max_current_180 = DT_INST_PROP(n, max_current_180),                     \
			  .power_delay = DT_INST_PROP_OR(n, power_delay_ms, 0),                    \
			  .host_caps = {.vol_180_support = false,                                  \
					.vol_300_support = false,                                  \
					.vol_330_support = true,                                   \
					.suspend_res_support = false,                              \
					.sdma_support = false,                                     \
					.high_spd_support = true,                                  \
					.adma_2_support = false,                                   \
					.max_blk_len = 0,                                          \
					.ddr50_support = false,                                    \
					.sdr104_support = false,                                   \
					.sdr50_support = false,                                    \
					.uhs_2_support = false,                                    \
					.bus_8_bit_support = false,                                \
					.bus_4_bit_support =                                       \
						(DT_INST_PROP(n, bus_width) == 4) ? true : false,  \
					.hs200_support = false,                                    \
					.hs400_support = false}}};                                 \
                                                                                                   \
	static struct sdhc_rtl87x3g_data sdhc_rtl87x3g_##n##_data = {                              \
		.bus_width = DT_INST_PROP(n, bus_width),                                           \
		.src_clock = SDHC_SRC_CLOCK_40M,                                                   \
		.bus_clock = 0, /* idle until driver_init() */                                     \
		.bus_delay = SDHC_BUS_DELAY_DEFAULT,                                               \
		.power_mode = SDHC_POWER_OFF,                                                       \
		.timing = SDHC_TIMING_LEGACY,                                                      \
	};                                                                                         \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(n, sdhc_rtl87x3g_pm_action);                                      \
	DEVICE_DT_INST_DEFINE(n, &sdhc_rtl87x3g_init, PM_DEVICE_DT_INST_GET(n),                    \
			      &sdhc_rtl87x3g_##n##_data, &sdhc_rtl87x3g_##n##_config, POST_KERNEL, \
			      CONFIG_SDHC_INIT_PRIORITY, &sdhc_api);

DT_INST_FOREACH_STATUS_OKAY(SDHC_RTL87X3G_INIT)
