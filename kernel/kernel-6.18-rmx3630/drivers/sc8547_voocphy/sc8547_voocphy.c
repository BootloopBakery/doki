// SPDX-License-Identifier: GPL-2.0
/*
 * Southchip SC8547 / SC8547A 2:1 Charge Pump + Hardware VOOCPHY Driver
 * Clean Linux 6.18 GKI DDK implementation for realme 10 4G (RMX3630 / doki).
 *
 * Coordinates with bq2589x_charger (primary_chg) via MediaTek charger_class
 * direct-charging handoff and reads cell telemetry from the standard Linux
 * battery power_supply. Supports SVOOC (2:1, capped to RMX3630 33W limits),
 * VOOC 3.0, and VOOC 2.0 while leaving standard USB / BC1.2 / ADB untouched.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "charger_class.h"

/* SC8547 register map */
#define SC8547_REG_00			0x00 /* BAT_OVP */
#define SC8547_REG_01			0x01 /* BAT_OCP */
#define SC8547_REG_02			0x02 /* AC_OVP */
#define SC8547_REG_03			0x03 /* VDROP_OVP */
#define SC8547_REG_04			0x04 /* VBUS_OVP */
#define SC8547_REG_05			0x05 /* IBUS_OCP_UCP */
#define SC8547_REG_06			0x06 /* CONVERTER_STATE / TSHUT / DIAG */
#define SC8547_REG_07			0x07 /* CHG_EN / REG_RESET / FSW */
#define SC8547_REG_08			0x08 /* SS_TIMEOUT / VOUT_OVP / RSNS */
#define SC8547_REG_09			0x09 /* CHG_MODE (2:1/1:1) / WATCHDOG */
#define SC8547_REG_0D			0x0d /* PMID2OUT UVP/OVP */
#define SC8547_REG_0E			0x0e /* INT_STAT */
#define SC8547_REG_0F			0x0f /* INT_FLAG */
#define SC8547_REG_10			0x10 /* INT_MASK */
#define SC8547_REG_11			0x11 /* ADC_CTRL */
#define SC8547_REG_13			0x13 /* IBUS ADC H/L (1.875 mA/LSB) */
#define SC8547_REG_15			0x15 /* VBUS ADC H/L (3.75 mV/LSB) */
#define SC8547_REG_17			0x17 /* VAC  ADC H/L (5 mV/LSB) */
#define SC8547_REG_19			0x19 /* VOUT ADC H/L (1.25 mV/LSB) */
#define SC8547_REG_1B			0x1b /* VBAT ADC H/L (1.25 mV/LSB) */
#define SC8547_REG_21			0x21 /* DPDM_CTRL1 */
#define SC8547_REG_22			0x22 /* DPDM_CTRL2 */
#define SC8547_REG_23			0x23 /* DPDM_STAT (VDP/VDM) */
#define SC8547_REG_2B			0x2b /* VOOC_CTRL */
#define SC8547_REG_2C			0x2c /* TX_WDATA_H (bits 9:8) */
#define SC8547_REG_2D			0x2d /* TX_WDATA_L (bits 7:0) */
#define SC8547_REG_2E			0x2e /* RX_RDATA */
#define SC8547_REG_2F			0x2f /* VOOC_FLAG */
#define SC8547_REG_30			0x30 /* VOOC_MASK */
#define SC8547_REG_31			0x31 /* PREDATA_H */
#define SC8547_REG_32			0x32 /* PREDATA_L */
#define SC8547_REG_33			0x33 /* VOOC_OPTION */
#define SC8547_REG_36			0x36 /* DEVICE_ID */
#define SC8547_REG_3A			0x3a /* VOOC_TIMING */

#define SC8547A_DEVICE_ID		0x67

/* SC8547_REG_06 fault flags */
#define SC8547_TSHUT_FLAG		BIT(7)
#define SC8547_TSHUT_STAT		BIT(6)
#define SC8547_PIN_DIAG_FAIL_FLAG	BIT(0)

/* SC8547_REG_0F protection flags */
#define SC8547_VOUT_OVP_FLAG		BIT(7)
#define SC8547_VBAT_OVP_FLAG		BIT(6)
#define SC8547_IBAT_OCP_FLAG		BIT(5)
#define SC8547_VBUS_OVP_FLAG		BIT(4)
#define SC8547_IBUS_OCP_FLAG		BIT(3)
#define SC8547_IBUS_UCP_FALL_FLAG	BIT(2)
#define SC8547_FATAL_FAULT_MASK		(SC8547_VOUT_OVP_FLAG | \
					 SC8547_VBAT_OVP_FLAG | \
					 SC8547_IBAT_OCP_FLAG | \
					 SC8547_VBUS_OVP_FLAG | \
					 SC8547_IBUS_OCP_FLAG)

/* SC8547_REG_2F VOOCPHY flags */
#define VOOC_FLAG_TXDATA_WR_FAIL	BIT(3)
#define VOOC_FLAG_RX_START		BIT(2)
#define VOOC_FLAG_RXDATA_DONE		BIT(1)
#define VOOC_FLAG_TXDATA_DONE		BIT(0)

/* VOOCPHY framing (10-bit TX reversed on wire, 8-bit RX) */
#define VOOC_FIRST_FRAME		0xa8
#define VOOC_MAX_IGNORE_FRAMES		6

#define VOOC2_HEAD			0x05
#define VOOC3_HEAD			0x03
#define SVOOC_HEAD			0x04

#define VOOC2_INVERT_HEAD		0x05
#define VOOC3_INVERT_HEAD		0x06
#define SVOOC_INVERT_HEAD		0x01

#define VOOC_PREDATA_VOOC20		0xa002
#define VOOC_PREDATA_VOOC30		0xa001
#define VOOC_PREDATA_SVOOC		0x2002

/* Circuit-R default bits (RMX3630 single-CP, non-parallel) */
#define VOOC2_CIRCUIT_R_L		0x04 /* bit5=1 */
#define VOOC2_CIRCUIT_R_H		0x00
#define SVOOC_CIRCUIT_R_L		0x06 /* bit4=1, bit5=1 */
#define SVOOC_CIRCUIT_R_H		0x00
#define VOOC3_CIRCUIT_R_L		0x0c /* bit5=1, bit6=1 */
#define VOOC3_CIRCUIT_R_H		0x00

/* VOOCPHY adapter commands */
#define VOOC_CMD_NULL			0x00
#define VOOC_CMD_GET_BATT_VOL		0x01
#define VOOC_CMD_IS_VBUS_OK		0x02
#define VOOC_CMD_ASK_CURRENT_LEVEL	0x03
#define VOOC_CMD_ASK_FASTCHG_ORNOT	0x04
#define VOOC_CMD_TELL_MODEL		0x05
#define VOOC_CMD_TELL_USB_BAD		0x09
#define VOOC_CMD_ASK_AP_STATUS		0x0a
#define VOOC_CMD_IDENTIFICATION		0x0c
#define VOOC_CMD_ASK_BAT_MODEL		0x0d
#define VOOC_CMD_RECV_0E		0x0e
#define VOOC_CMD_RECV_0F		0x0f
#define VOOC_CMD_CHECK_COMMU_PROC	0xf1
#define VOOC_CMD_TELL_MODEL_PROC	0xf2
#define VOOC_CMD_ASK_BATT_SYS_PROC	0xf3
#define VOOC_CMD_UNKNOWN		0xff

#define BATT_SYS_ROWS			6
#define BATT_SYS_VOL_CUR_PAIR		0x0c
#define VBATT_BASE_MV			3404
#define VBATT_STEP_MV			10

/* RMX3630 hardware limits (from stock DTBO) */
#define RMX3630_OVP_REG			0x0e /* 0x20 | 0x0e = 0x2e -> 4.65V */
#define RMX3630_OCP_REG			0x08 /* 0x20 | 0x08 = 0x28 -> 3.6A */
#define RMX3630_MAX_IBUS_MA		3500 /* HW CP hard ceiling */
#define RMX3630_MAX_TARGET_100MA	30   /* 3.0A IBUS (~30-33W SVOOC) */
#define RMX3630_MIN_TARGET_100MA	10   /* 1.0A IBUS */
#define RMX3630_VBUS_LOW_MV		100
#define RMX3630_VBUS_HIGH_MV		200
#define RMX3630_TEMP_MIN_DECIC		0    /* 0.0 C */
#define RMX3630_TEMP_MAX_DECIC		500  /* 50.0 C */
#define RMX3630_SOC_MAX			90   /* Exit to BQ25890H CV at 90% */
#define RMX3630_FULL_VOL_NORMAL_MV	4484 /* 0x1184 */
#define RMX3630_FULL_VOL_COLD_MV	4434 /* 0x1152 */
#define RMX3630_FULL_VOL_WARM_MV	4130 /* 0x1022 */
#define RMX3630_WARM_ALLOW_VOL_MV	4000
#define RMX3630_WARM_ALLOW_SOC		50

#define HANDSHAKE_DELAY_MS		1200
#define HANDSHAKE_TIMEOUT_MS		4000
#define MONITOR_PERIOD_MS		500
#define COMM_WATCHDOG_MS		1800
#define STEP_DEBOUNCE_TICKS		3

enum vooc_adapter_kind {
	VOOC_ADAPTER_NONE = 0,
	VOOC_ADAPTER_VOOC20,
	VOOC_ADAPTER_VOOC30,
	VOOC_ADAPTER_SVOOC,
};

enum vooc_state {
	VOOC_STATE_IDLE = 0,
	VOOC_STATE_HANDSHAKING,
	VOOC_STATE_CHARGING,
	VOOC_STATE_DONE,
	VOOC_STATE_FAULT,
};

enum vooc_vbus_status {
	VOOC_VBUS_UNKNOWN = 0,
	VOOC_VBUS_NORMAL,
	VOOC_VBUS_HIGH,
	VOOC_VBUS_LOW,
};

struct vooc_step {
	u16 vbat_mv;
	u8 ibus_100ma;
	bool exit_fastchg;
};

/* RMX3630 stock svooc_batt_sys_curve / vooc_batt_sys_curve (6 rows x 7 bits) */
static const u8 rmx3630_batt_sys_curve[BATT_SYS_ROWS][7] = {
	{ 0, 1, 0, 1, 0, 0, 0 },
	{ 1, 1, 1, 1, 0, 0, 0 },
	{ 0, 0, 1, 1, 0, 1, 0 },
	{ 1, 1, 1, 1, 0, 0, 0 },
	{ 0, 0, 0, 1, 0, 1, 1 },
	{ 1, 1, 1, 1, 0, 0, 0 },
};

/*
 * RMX3630 multistep SVOOC charging curves (from stock DTBO svooc_charge_strategy).
 * Units: vbat_mv in mV, ibus_100ma in 100 mA (2:1 CP -> ~2x IBAT).
 */
static const struct vooc_step svooc_curve_normal[] = {
	{ 4200, 30, false }, /* 3.0A IBUS (~6.0A IBAT / ~30-33W) */
	{ 4454, 25, false }, /* 2.5A IBUS */
	{ 4454, 23, false }, /* 2.3A IBUS */
	{ 4454, 20, false }, /* 2.0A IBUS */
	{ 4474, 17, false }, /* 1.7A IBUS */
	{ 4474, 15, false }, /* 1.5A IBUS */
	{ 4484, 10, true  }, /* 1.0A IBUS -> handoff to BQ25890H CV */
};

static const struct vooc_step svooc_curve_little_cool[] = {
	{ 4454, 20, false },
	{ 4474, 15, false },
	{ 4484, 10, true  },
};

static const struct vooc_step svooc_curve_cool[] = {
	{ 4184, 20, false },
	{ 4424, 15, false },
	{ 4434, 10, true  },
};

static const struct vooc_step svooc_curve_little_cold[] = {
	{ 4184, 15, false },
	{ 4434, 10, true  },
};

static const struct vooc_step svooc_curve_warm[] = {
	{ 4130, 10, true  },
};

/* 1:1 bypass VOOC 3.0 curve (5V input, 1:1 current) */
static const struct vooc_step vooc_curve_normal[] = {
	{ 4475, 30, false },
	{ 4480, 20, true  },
};

static const struct vooc_step vooc_curve_cool[] = {
	{ 4420, 30, false },
	{ 4430, 20, true  },
};

struct sc8547_vooc {
	struct device *dev;
	struct i2c_client *client;
	struct mutex lock;
	struct mutex i2c_lock;

	struct gpio_desc *switch_gpio;
	struct gpio_desc *chargerid_gpio;
	int chargerid_legacy_gpio;
	struct pinctrl *pinctrl;
	struct pinctrl_state *sw_active;
	struct pinctrl_state *sw_sleep;
	struct pinctrl_state *chid_active;
	struct pinctrl_state *chid_sleep;
	struct pinctrl_state *irq_active;
	struct pinctrl_state *irq_sleep;

	struct power_supply *psy;
	struct power_supply_desc psy_desc;
	struct notifier_block psy_nb;
	struct charger_device *primary_chg;
	struct wakeup_source *ws;
	bool ws_held;

	struct delayed_work detect_work;
	struct delayed_work monitor_work;
	struct work_struct psy_event_work;

	u8 chip_id;
	bool enabled;
	bool dcp_attached;
	bool attempted_this_plug;
	bool reactive_retried;
	bool direct_chg_claimed;
	bool cp_mos_enabled;

	enum vooc_state state;
	enum vooc_adapter_kind adapter_kind;
	enum vooc_vbus_status vbus_status;
	u8 adapter_model;

	/* Protocol state */
	u8 rx_byte;
	u8 vooc_flag;
	u8 tx_buf[2];
	u8 vooc_head;
	bool move_head;
	bool start_valid_frame;
	u8 ignore_frames;
	u8 ask_cmd;
	u8 pre_cmd;
	u8 vooc2_next_cmd;
	u8 vooc2_detect_cnt;
	bool ask_vooc3_detect;
	bool fastchg_allow;
	bool adapter_check_ok;
	u8 check_commu_cnt;
	u8 ask_check_cnt;
	u8 rand_l;
	u8 rand_h;
	u16 code_id_local;
	u16 code_id_far;
	u8 code_id_next_l;
	u8 code_id_next_h;
	u8 model_cnt;
	u8 batt_sys_cnt;
	bool ask_bat_model_done;
	bool ask_current_first;
	u8 target_ibus_100ma;
	u8 need_change_curr;
	u8 cur_step_idx;
	u8 step_over_cnt;
	ktime_t last_rx_time;

	/* Live telemetry */
	int cp_vbus_mv;
	int cp_vsys_mv;
	int cp_vbat_mv;
	int cp_vac_mv;
	int cp_ibus_ma;
	int gauge_vbat_mv;
	int batt_soc;
	int batt_temp_decic;
};

/* ---- Low-level I2C helpers ---- */

static int sc_read_byte(struct sc8547_vooc *sc, u8 reg, u8 *val)
{
	int ret;

	mutex_lock(&sc->i2c_lock);
	ret = i2c_smbus_read_byte_data(sc->client, reg);
	mutex_unlock(&sc->i2c_lock);
	if (ret < 0)
		return ret;
	*val = (u8)ret;
	return 0;
}

static int sc_write_byte(struct sc8547_vooc *sc, u8 reg, u8 val)
{
	int ret;

	mutex_lock(&sc->i2c_lock);
	ret = i2c_smbus_write_byte_data(sc->client, reg, val);
	mutex_unlock(&sc->i2c_lock);
	return ret;
}

static int sc_update_bits(struct sc8547_vooc *sc, u8 reg, u8 mask, u8 val)
{
	int ret;
	u8 cur;

	mutex_lock(&sc->i2c_lock);
	ret = i2c_smbus_read_byte_data(sc->client, reg);
	if (ret >= 0) {
		cur = (u8)ret;
		val = (cur & ~mask) | (val & mask);
		if (val != cur)
			ret = i2c_smbus_write_byte_data(sc->client, reg, val);
		else
			ret = 0;
	}
	mutex_unlock(&sc->i2c_lock);
	return ret;
}

static int sc_read_word(struct sc8547_vooc *sc, u8 reg, u16 *val)
{
	int ret;

	mutex_lock(&sc->i2c_lock);
	ret = i2c_smbus_read_word_data(sc->client, reg);
	mutex_unlock(&sc->i2c_lock);
	if (ret < 0)
		return ret;
	*val = (u16)ret;
	return 0;
}

static int sc_write_word(struct sc8547_vooc *sc, u8 reg, u16 val)
{
	int ret;

	mutex_lock(&sc->i2c_lock);
	ret = i2c_smbus_write_word_data(sc->client, reg, val);
	mutex_unlock(&sc->i2c_lock);
	return ret;
}

static int sc_read_block(struct sc8547_vooc *sc, u8 reg, u8 *buf, u8 len)
{
	int ret;

	mutex_lock(&sc->i2c_lock);
	ret = i2c_smbus_read_i2c_block_data(sc->client, reg, len, buf);
	mutex_unlock(&sc->i2c_lock);
	return ret < 0 ? ret : 0;
}

/* ---- D+/D- switch & BQ25890H handoff ---- */

static void sc_set_dpdm_switch(struct sc8547_vooc *sc, bool vooc_mode)
{
	if (vooc_mode) {
		/* Stage 1: route USB-C D+/D- away from AP USB to VOOC/chargerid path (GPIO 151) */
		if (sc->pinctrl && !IS_ERR_OR_NULL(sc->chid_active))
			pinctrl_select_state(sc->pinctrl, sc->chid_active);
		if (sc->chargerid_gpio)
			gpiod_set_value_cansleep(sc->chargerid_gpio, 1);
		usleep_range(5000, 6000);
		/* Stage 2: connect D+/D- to SC8547 VOOCPHY (GPIO 155) */
		if (sc->pinctrl && !IS_ERR_OR_NULL(sc->sw_active))
			pinctrl_select_state(sc->pinctrl, sc->sw_active);
		if (sc->switch_gpio)
			gpiod_set_value_cansleep(sc->switch_gpio, 1);
	} else {
		if (sc->pinctrl && !IS_ERR_OR_NULL(sc->sw_sleep))
			pinctrl_select_state(sc->pinctrl, sc->sw_sleep);
		if (sc->switch_gpio)
			gpiod_set_value_cansleep(sc->switch_gpio, 0);
		if (sc->pinctrl && !IS_ERR_OR_NULL(sc->chid_sleep))
			pinctrl_select_state(sc->pinctrl, sc->chid_sleep);
		if (sc->chargerid_gpio)
			gpiod_set_value_cansleep(sc->chargerid_gpio, 0);
	}
}

static void sc_claim_primary_chg(struct sc8547_vooc *sc, bool claim)
{
	if (sc->direct_chg_claimed == claim)
		return;

	if (!sc->primary_chg)
		sc->primary_chg = get_charger_by_name("primary_chg");

	if (sc->primary_chg) {
		int ret = charger_dev_enable_direct_charging(sc->primary_chg, claim);

		if (ret)
			dev_warn(sc->dev, "primary_chg direct_charging(%d) failed: %d\n",
				 claim, ret);
	}
	sc->direct_chg_claimed = claim;
}

/* ---- Battery & BQ25890H telemetry ---- */

static bool sc_read_battery_telemetry(struct sc8547_vooc *sc)
{
	struct power_supply *bat_psy;
	union power_supply_propval val;
	bool ok = true;

	bat_psy = power_supply_get_by_name("battery");
	if (!bat_psy)
		return false;

	if (!power_supply_get_property(bat_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val))
		sc->gauge_vbat_mv = val.intval / 1000;
	else
		ok = false;

	if (!power_supply_get_property(bat_psy, POWER_SUPPLY_PROP_CAPACITY, &val))
		sc->batt_soc = val.intval;
	else
		ok = false;

	if (!power_supply_get_property(bat_psy, POWER_SUPPLY_PROP_TEMP, &val))
		sc->batt_temp_decic = val.intval;
	else
		ok = false;

	power_supply_put(bat_psy);
	return ok;
}

static bool sc_is_dcp_online(struct sc8547_vooc *sc, bool *online_out)
{
	struct power_supply *bq_psy;
	union power_supply_propval on = { 0 }, usb = { 0 };
	bool dcp = false;

	*online_out = false;
	bq_psy = power_supply_get_by_name("bq2589x");
	if (!bq_psy)
		return false;

	if (!power_supply_get_property(bq_psy, POWER_SUPPLY_PROP_ONLINE, &on) &&
	    on.intval) {
		*online_out = true;
		if (!power_supply_get_property(bq_psy, POWER_SUPPLY_PROP_USB_TYPE, &usb) &&
		    usb.intval == POWER_SUPPLY_USB_TYPE_DCP)
			dcp = true;
	}

	power_supply_put(bq_psy);
	return dcp;
}

/* ---- SC8547 hardware control ---- */

static void sc_read_vbus_mv(struct sc8547_vooc *sc)
{
	u8 vbus[2] = { 0 };

	if (!sc_read_block(sc, SC8547_REG_15, vbus, 2))
		sc->cp_vbus_mv = ((((u32)vbus[0] & 0x0f) << 8) | vbus[1]) * 375 / 100;
}

static void sc_read_adc(struct sc8547_vooc *sc)
{
	u8 blk[4] = { 0 };
	u8 vac[2] = { 0 };

	if (!sc_read_block(sc, SC8547_REG_19, blk, 4)) {
		sc->cp_vsys_mv = (((u32)blk[0] << 8) | blk[1]) * 125 / 100;
		sc->cp_vbat_mv = (((u32)blk[2] << 8) | blk[3]) * 125 / 100;
	}
	if (!sc_read_block(sc, SC8547_REG_13, blk, 4)) {
		sc->cp_ibus_ma = (((u32)blk[0] << 8) | blk[1]) * 1875 / 1000;
		sc->cp_vbus_mv = ((((u32)blk[2] & 0x0f) << 8) | blk[3]) * 375 / 100;
	}
	if (!sc_read_block(sc, SC8547_REG_17, vac, 2))
		sc->cp_vac_mv = ((((u32)vac[0] & 0x0f) << 8) | vac[1]) * 5;
}

static void sc_init_device(struct sc8547_vooc *sc)
{
	sc_write_byte(sc, SC8547_REG_11, 0x00); /* ADC disable */
	sc_write_byte(sc, SC8547_REG_02, 0x01); /* VAC_OVP: 12V */
	sc_write_byte(sc, SC8547_REG_04, 0x50); /* VBUS_OVP: 10V */
	sc_write_byte(sc, SC8547_REG_00, 0x20 | (RMX3630_OVP_REG & 0x1f)); /* VBAT_OVP: 4.65V */
	sc_write_byte(sc, SC8547_REG_05, 0x20 | (RMX3630_OCP_REG & 0x0f)); /* IBUS_OCP: 3.6A */
	sc_write_byte(sc, SC8547_REG_01, 0xbf); /* IBAT_OCP */
	sc_write_byte(sc, SC8547_REG_2B, 0x00); /* VOOC disable */
	sc_write_byte(sc, SC8547_REG_3A, 0x60);
	sc_update_bits(sc, SC8547_REG_09, BIT(4), BIT(4)); /* mask UCP rise */
	sc_write_byte(sc, SC8547_REG_10, 0x02); /* mask insert irq */
}

static void sc_hw_reset_voocphy(struct sc8547_vooc *sc)
{
	sc_write_byte(sc, SC8547_REG_07, 0x04); /* CHG_EN=0 */
	sc->cp_mos_enabled = false;
	sc_write_byte(sc, SC8547_REG_00, 0x20 | (RMX3630_OVP_REG & 0x1f));
	sc_write_byte(sc, SC8547_REG_02, 0x01);
	sc_write_byte(sc, SC8547_REG_04, 0x50);
	sc_write_byte(sc, SC8547_REG_05, 0x20 | (RMX3630_OCP_REG & 0x0f));
	sc_write_byte(sc, SC8547_REG_09, 0x10); /* WDT disable */
	sc_write_byte(sc, SC8547_REG_11, 0x00); /* ADC disable */
	sc_write_byte(sc, SC8547_REG_2C, 0x00);
	sc_write_byte(sc, SC8547_REG_2D, 0x00);
	sc_write_byte(sc, SC8547_REG_30, 0x7f); /* mask VOOCPHY irqs */
	sc_write_byte(sc, SC8547_REG_21, 0xc0); /* D+/D- HiZ */
	sc_write_byte(sc, SC8547_REG_2B, 0x00); /* VOOC disable */
	sc_write_word(sc, SC8547_REG_31, 0x0000);
	sc_write_byte(sc, SC8547_REG_10, 0x02);
}

static void sc_hw_init_voocphy(struct sc8547_vooc *sc)
{
	u8 val = 0;

	sc_update_bits(sc, SC8547_REG_07, BIT(6), BIT(6)); /* soft reset */
	usleep_range(2000, 3000);
	sc_init_device(sc);

	sc_write_word(sc, SC8547_REG_31, 0x0000);
	if (!sc_read_byte(sc, SC8547_REG_3A, &val))
		sc_write_byte(sc, SC8547_REG_3A, val | BIT(6));

	/* Enable DPDM VOOCPHY transceiver (match stock sc8547_init_vooc: ADC stays off until stage 2) */
	sc_write_byte(sc, SC8547_REG_21, 0x21);
	sc_write_byte(sc, SC8547_REG_22, 0x00);
	sc_write_byte(sc, SC8547_REG_33, 0xd1);
	sc_write_byte(sc, SC8547_REG_2C, 0x00);
	sc_write_byte(sc, SC8547_REG_2D, 0x00);
	sc_write_byte(sc, SC8547_REG_30, 0x05); /* unmask RXDATA_DONE */

	/* Clear any stale latched flags before starting handshake */
	sc_read_byte(sc, SC8547_REG_2F, &val);
	sc_read_byte(sc, SC8547_REG_0F, &val);
}

static void sc_hw_reactive_voocphy(struct sc8547_vooc *sc)
{
	u8 val = 0;

	sc_write_word(sc, SC8547_REG_31, 0x0000);
	if (!sc_read_byte(sc, SC8547_REG_3A, &val))
		sc_write_byte(sc, SC8547_REG_3A, val | (3 << 5));

	sc_write_byte(sc, SC8547_REG_21, 0x21);
	sc_write_byte(sc, SC8547_REG_22, 0x00);
	sc_write_byte(sc, SC8547_REG_33, 0xd1);
	sc_write_byte(sc, SC8547_REG_2C, 0x00);
	sc_write_byte(sc, SC8547_REG_2D, 0x00);
	sc_write_byte(sc, SC8547_REG_30, 0x05);
	sc_read_byte(sc, SC8547_REG_2F, &val);
	sc_write_byte(sc, SC8547_REG_2B, 0x81);
}

static void sc_hw_config_mode(struct sc8547_vooc *sc)
{
	sc_write_byte(sc, SC8547_REG_02, 0x01); /* VAC_OVP 12V */
	sc_write_byte(sc, SC8547_REG_04, 0x50); /* VBUS_OVP 10V */
	if (sc->adapter_kind == VOOC_ADAPTER_SVOOC) {
		sc_write_byte(sc, SC8547_REG_05, 0x20 | (RMX3630_OCP_REG & 0x0f));
		sc_write_byte(sc, SC8547_REG_09, 0x13); /* 2:1 CP + 1000ms WDT */
		sc_write_byte(sc, SC8547_REG_0D, 0x70); /* PMID2OUT OVP/UVP */
	} else {
		sc_write_byte(sc, SC8547_REG_05, 0x2c); /* 1:1 bypass OCP */
		sc_write_byte(sc, SC8547_REG_09, 0x93); /* 1:1 bypass + 1000ms WDT */
	}
	sc_write_byte(sc, SC8547_REG_11, 0x80); /* ADC enable */
	sc_write_byte(sc, SC8547_REG_33, 0xd1);
	sc_write_byte(sc, SC8547_REG_3A, 0x60);
}

static void sc_set_cp_mos(struct sc8547_vooc *sc, bool enable)
{
	if (sc->cp_mos_enabled == enable)
		return;
	sc_write_byte(sc, SC8547_REG_07, enable ? 0x84 : 0x04);
	sc->cp_mos_enabled = enable;
}

/* ---- Strategy & safety checks ---- */

static bool sc_fastchg_conditions_ok_cached(const struct sc8547_vooc *sc)
{
	if (!sc->enabled)
		return false;
	if (sc->gauge_vbat_mv < 2000)
		return false;
	if (sc->batt_soc < 0 || sc->batt_soc >= RMX3630_SOC_MAX)
		return false;
	if (sc->batt_temp_decic < RMX3630_TEMP_MIN_DECIC ||
	    sc->batt_temp_decic >= RMX3630_TEMP_MAX_DECIC)
		return false;
	/* Warm band (44..50 C) only allowed below 50% SOC and 4.0V */
	if (sc->batt_temp_decic >= 440 &&
	    (sc->batt_soc >= RMX3630_WARM_ALLOW_SOC ||
	     sc->gauge_vbat_mv >= RMX3630_WARM_ALLOW_VOL_MV))
		return false;
	if (sc->gauge_vbat_mv >= RMX3630_FULL_VOL_NORMAL_MV)
		return false;
	return true;
}

static bool sc_fastchg_conditions_ok(struct sc8547_vooc *sc)
{
	if (!sc->enabled)
		return false;
	if (!sc_read_battery_telemetry(sc))
		return false;
	return sc_fastchg_conditions_ok_cached(sc);
}

static const struct vooc_step *sc_select_curve(struct sc8547_vooc *sc,
					       size_t *count)
{
	int t = sc->batt_temp_decic;

	if (sc->adapter_kind != VOOC_ADAPTER_SVOOC) {
		if (t < 120) {
			*count = ARRAY_SIZE(vooc_curve_cool);
			return vooc_curve_cool;
		}
		*count = ARRAY_SIZE(vooc_curve_normal);
		return vooc_curve_normal;
	}

	if (t < 50) {
		*count = ARRAY_SIZE(svooc_curve_little_cold);
		return svooc_curve_little_cold;
	}
	if (t < 120) {
		*count = ARRAY_SIZE(svooc_curve_cool);
		return svooc_curve_cool;
	}
	if (t < 160) {
		*count = ARRAY_SIZE(svooc_curve_little_cool);
		return svooc_curve_little_cool;
	}
	if (t < 440) {
		*count = ARRAY_SIZE(svooc_curve_normal);
		return svooc_curve_normal;
	}
	*count = ARRAY_SIZE(svooc_curve_warm);
	return svooc_curve_warm;
}

static int sc_full_voltage_for_temp(int temp_decic)
{
	if (temp_decic < 120)
		return RMX3630_FULL_VOL_COLD_MV;
	if (temp_decic >= 440)
		return RMX3630_FULL_VOL_WARM_MV;
	return RMX3630_FULL_VOL_NORMAL_MV;
}

static void sc_reset_protocol_vars(struct sc8547_vooc *sc)
{
	sc->adapter_kind = VOOC_ADAPTER_SVOOC;
	sc->vbus_status = VOOC_VBUS_UNKNOWN;
	sc->adapter_model = 0;
	sc->rx_byte = 0;
	sc->vooc_flag = 0;
	sc->tx_buf[0] = SVOOC_INVERT_HEAD;
	sc->tx_buf[1] = 0;
	sc->vooc_head = SVOOC_INVERT_HEAD;
	sc->move_head = false;
	sc->start_valid_frame = false;
	sc->ignore_frames = 0;
	sc->ask_cmd = VOOC_CMD_UNKNOWN;
	sc->pre_cmd = VOOC_CMD_UNKNOWN;
	sc->vooc2_next_cmd = VOOC_CMD_ASK_FASTCHG_ORNOT;
	sc->vooc2_detect_cnt = 3;
	sc->ask_vooc3_detect = false;
	sc->fastchg_allow = false;
	sc->adapter_check_ok = false;
	sc->check_commu_cnt = 0;
	sc->ask_check_cnt = 3;
	sc->code_id_local = 0xffff;
	sc->code_id_far = 0;
	sc->model_cnt = 0;
	sc->batt_sys_cnt = 0;
	sc->ask_bat_model_done = false;
	sc->ask_current_first = true;
	sc->target_ibus_100ma = RMX3630_MIN_TARGET_100MA;
	sc->need_change_curr = 0;
	sc->cur_step_idx = 0;
	sc->step_over_cnt = 0;
}

static void sc_hold_ws(struct sc8547_vooc *sc, bool hold)
{
	if (!sc->ws || sc->ws_held == hold)
		return;
	if (hold)
		__pm_stay_awake(sc->ws);
	else
		__pm_relax(sc->ws);
	sc->ws_held = hold;
}

/* Caller must hold sc->lock */
static void sc_stop_session_locked(struct sc8547_vooc *sc,
				   enum vooc_state next_state,
				   const char *reason)
{
	if (sc->state != VOOC_STATE_IDLE || sc->cp_mos_enabled ||
	    sc->direct_chg_claimed) {
		dev_info(sc->dev, "stopping VOOCPHY (%s, state=%d->%d, last_rx=0x%02x flag=0x%02x vbus=%dmV)\n",
			 reason, sc->state, next_state, sc->rx_byte,
			 sc->vooc_flag, sc->cp_vbus_mv);
	}

	sc_hw_reset_voocphy(sc);
	sc_set_dpdm_switch(sc, false);
	sc_claim_primary_chg(sc, false);
	sc_hold_ws(sc, false);

	sc->state = next_state;
	sc->adapter_kind = VOOC_ADAPTER_NONE;
	sc->vbus_status = VOOC_VBUS_UNKNOWN;
	sc->cp_vbus_mv = 0;
	sc->cp_vbat_mv = 0;
	sc->cp_ibus_ma = 0;
	sc->target_ibus_100ma = 0;

	cancel_delayed_work(&sc->monitor_work);
	if (sc->psy)
		power_supply_changed(sc->psy);
}

/* ---- VOOCPHY 10-bit wire encoding & command handlers ---- */

static inline void tx_write_bits(u8 *dst, u8 mask, u8 val)
{
	unsigned int shift = __ffs(mask);

	*dst = (*dst & ~mask) | ((val << shift) & mask);
}

static void sc_send_tx_frame(struct sc8547_vooc *sc)
{
	u32 src = (((u32)sc->tx_buf[1] & 0x03) << 8) | sc->tx_buf[0];
	u32 rev = 0;
	u16 word;
	int i;

	for (i = 0; i < 10; i++)
		if (src & BIT(i))
			rev |= BIT(9 - i);

	if (sc->move_head) {
		rev >>= 1;
		sc->move_head = false;
	}

	sc->tx_buf[1] = (rev >> 8) & 0x03;
	sc->tx_buf[0] = rev & 0xff;

	/*
	 * Little-endian word write to REG_2C puts tx_buf[1] (bits 9:8) in
	 * REG_2C and tx_buf[0] (bits 7:0) in REG_2D, matching SC8547 hardware.
	 */
	word = ((u16)sc->tx_buf[0] << 8) | sc->tx_buf[1];
	sc_write_word(sc, SC8547_REG_2C, word);

	if (sc->ask_cmd == VOOC_CMD_GET_BATT_VOL)
		sc_write_word(sc, SC8547_REG_31, word);
}

static bool sc_decode_rx_header(struct sc8547_vooc *sc, u8 *mesg_out)
{
	u8 head = (sc->rx_byte >> 5) & 0x07;
	u8 move = (sc->rx_byte >> 4) & 0x07;

	if (head == VOOC2_HEAD && move == VOOC3_HEAD)
		move = 0;

	if (head == SVOOC_HEAD || move == SVOOC_HEAD) {
		sc->move_head = (head != SVOOC_HEAD);
		sc->vooc_head = SVOOC_INVERT_HEAD;
		sc->adapter_kind = VOOC_ADAPTER_SVOOC;
	} else if (head == VOOC3_HEAD || move == VOOC3_HEAD) {
		sc->move_head = (head != VOOC3_HEAD);
		sc->vooc_head = VOOC3_INVERT_HEAD;
		sc->adapter_kind = VOOC_ADAPTER_VOOC30;
	} else if (head == VOOC2_HEAD || move == VOOC2_HEAD) {
		sc->move_head = (head != VOOC2_HEAD);
		if (sc->vooc2_detect_cnt) {
			sc->vooc2_detect_cnt--;
		} else if (!sc->ask_vooc3_detect) {
			sc->ask_vooc3_detect = true;
			sc->vooc2_detect_cnt = 3;
			sc->fastchg_allow = false;
			sc->adapter_kind = VOOC_ADAPTER_VOOC30;
			sc->vooc_head = VOOC3_INVERT_HEAD;
		} else {
			sc->adapter_kind = VOOC_ADAPTER_VOOC20;
			sc->vooc_head = VOOC2_INVERT_HEAD;
			sc->fastchg_allow = sc_fastchg_conditions_ok_cached(sc);
		}
	} else {
		return false;
	}

	if (!sc->move_head)
		*mesg_out = (sc->rx_byte & 0x1e) >> 1;
	else
		*mesg_out = sc->rx_byte & 0x0f;

	return true;
}

static void sc_handle_ask_fastchg_ornot(struct sc8547_vooc *sc)
{
	u8 allow = sc->fastchg_allow ? 1 : 0;

	switch (sc->adapter_kind) {
	case VOOC_ADAPTER_VOOC20:
		sc->vooc2_next_cmd = allow ? VOOC_CMD_IS_VBUS_OK
					   : VOOC_CMD_ASK_FASTCHG_ORNOT;
		tx_write_bits(&sc->tx_buf[0], 0xf8, VOOC2_CIRCUIT_R_L | allow);
		tx_write_bits(&sc->tx_buf[1], 0x03, VOOC2_CIRCUIT_R_H);
		break;
	case VOOC_ADAPTER_VOOC30:
		tx_write_bits(&sc->tx_buf[0], 0xf8, VOOC3_CIRCUIT_R_L | allow);
		tx_write_bits(&sc->tx_buf[1], 0x03, VOOC3_CIRCUIT_R_H);
		break;
	case VOOC_ADAPTER_SVOOC:
	default:
		tx_write_bits(&sc->tx_buf[0], 0xf8, SVOOC_CIRCUIT_R_L | allow);
		tx_write_bits(&sc->tx_buf[1], 0x03, SVOOC_CIRCUIT_R_H);
		break;
	}
}

static void sc_handle_identification(struct sc8547_vooc *sc)
{
	u16 rnd = 0;
	u8 rl, rh, cur_l, cur_h;

	if (sc->ask_check_cnt == 0)
		return;

	sc->ask_check_cnt--;
	sc->check_commu_cnt = 6;
	get_random_bytes(&rnd, sizeof(rnd));
	rl = (u8)(rnd & 0x7f);
	rh = (u8)((rnd >> 8) & 0x7f);
	sc->rand_l = rl;
	sc->rand_h = rh;
	sc->code_id_local = ((u16)rh << 9) | ((u16)rl << 1);
	sc->ask_cmd = VOOC_CMD_CHECK_COMMU_PROC;

	cur_l = (((rl >> 6) & 1) << 0) |
		(((rl >> 4) & 1) << 1) |
		(((rh >> 6) & 1) << 2) |
		((rl & 1) << 3) |
		((rh & 1) << 4);
	cur_h = (((rh >> 4) & 1) << 0) |
		(((rl >> 2) & 1) << 1);

	sc->code_id_next_l = (((rl >> 3) & 1) << 0) |
			     (((rh >> 5) & 1) << 1) |
			     (((rl >> 5) & 1) << 2) |
			     (((rh >> 1) & 1) << 3) |
			     (((rh >> 2) & 1) << 4);
	sc->code_id_next_h = (((rl >> 1) & 1) << 0) |
			     (((rh >> 3) & 1) << 1);

	tx_write_bits(&sc->tx_buf[0], 0xf8, cur_l);
	tx_write_bits(&sc->tx_buf[1], 0x03, cur_h);
}

static void sc_handle_check_commu_proc(struct sc8547_vooc *sc, u8 mesg)
{
	switch (sc->check_commu_cnt) {
	case 5:
		tx_write_bits(&sc->tx_buf[0], 0xf8, sc->code_id_next_l);
		tx_write_bits(&sc->tx_buf[1], 0x03, sc->code_id_next_h);
		break;
	case 4:
		sc->code_id_far = (u16)mesg << 12;
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
		break;
	case 3:
		sc->code_id_far |= (u16)mesg << 8;
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
		break;
	case 2:
		sc->code_id_far |= (u16)mesg << 4;
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
		break;
	case 1:
		sc->code_id_far = (sc->code_id_far | mesg) & 0xfefe;
		sc->adapter_check_ok = (sc->code_id_far == sc->code_id_local);
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
		sc->ask_cmd = VOOC_CMD_UNKNOWN;
		dev_info(sc->dev, "adapter auth %s (far=0x%04x local=0x%04x)\n",
			 sc->adapter_check_ok ? "OK" : "FAIL",
			 sc->code_id_far, sc->code_id_local);
		break;
	default:
		sc->ask_cmd = VOOC_CMD_UNKNOWN;
		break;
	}
}

static void sc_handle_tell_model_proc(struct sc8547_vooc *sc, u8 mesg)
{
	if (sc->model_cnt == 2) {
		sc->adapter_model = mesg << 4;
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
	} else if (sc->model_cnt == 1) {
		sc->adapter_model = (sc->adapter_model | mesg) & 0x7f;
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
		sc->ask_cmd = VOOC_CMD_UNKNOWN;
		dev_info(sc->dev, "detected VOOC adapter model=0x%02x kind=%d\n",
			 sc->adapter_model, sc->adapter_kind);
	} else {
		sc->ask_cmd = VOOC_CMD_UNKNOWN;
	}
}

static void sc_handle_ask_batt_sys_proc(struct sc8547_vooc *sc)
{
	if (sc->batt_sys_cnt > 0 && sc->batt_sys_cnt <= BATT_SYS_ROWS) {
		const u8 *row = rmx3630_batt_sys_curve[sc->batt_sys_cnt - 1];
		u8 low = (row[0] << 0) | (row[1] << 1) | (row[2] << 2) |
			 (row[3] << 3) | (row[4] << 4);
		u8 high = (row[5] << 0) | (row[6] << 1);

		tx_write_bits(&sc->tx_buf[0], 0xf8, low);
		tx_write_bits(&sc->tx_buf[1], 0x03, high);

		if (sc->batt_sys_cnt == 1) {
			sc->fastchg_allow = sc_fastchg_conditions_ok_cached(sc);
			sc->ask_bat_model_done = true;
			sc->ask_cmd = VOOC_CMD_UNKNOWN;
		}
	} else {
		sc->ask_cmd = VOOC_CMD_UNKNOWN;
	}
}

static void sc_handle_is_vbus_ok(struct sc8547_vooc *sc)
{
	int vbat = sc->gauge_vbat_mv > 2000 ? sc->gauge_vbat_mv : sc->cp_vbat_mv;
	int delta;

	sc_read_vbus_mv(sc);

	if (sc->adapter_kind == VOOC_ADAPTER_VOOC20)
		tx_write_bits(&sc->tx_buf[0], BIT(3), 1);

	delta = (sc->adapter_kind == VOOC_ADAPTER_SVOOC)
		? (sc->cp_vbus_mv - vbat * 2)
		: (sc->cp_vbus_mv - vbat);

	if (sc->cp_vbus_mv < 2000 || vbat < 2000) {
		sc->vbus_status = VOOC_VBUS_HIGH;
	} else if (delta < RMX3630_VBUS_LOW_MV) {
		sc->vbus_status = VOOC_VBUS_LOW;
	} else if (delta > RMX3630_VBUS_HIGH_MV) {
		sc->vbus_status = VOOC_VBUS_HIGH;
	} else {
		sc->vbus_status = VOOC_VBUS_NORMAL;
	}

	if (sc->vbus_status == VOOC_VBUS_HIGH) {
		tx_write_bits(&sc->tx_buf[0], BIT(4), 1);
	} else if (sc->vbus_status == VOOC_VBUS_NORMAL) {
		tx_write_bits(&sc->tx_buf[0], BIT(4), 1);
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
		tx_write_bits(&sc->tx_buf[0], BIT(3), 0);
		sc_set_cp_mos(sc, true);
		sc->state = VOOC_STATE_CHARGING;
		if (sc->adapter_kind == VOOC_ADAPTER_VOOC20)
			sc->vooc2_next_cmd = VOOC_CMD_ASK_CURRENT_LEVEL;
		mod_delayed_work(system_wq, &sc->monitor_work,
				 msecs_to_jiffies(MONITOR_PERIOD_MS));
		if (sc->psy)
			power_supply_changed(sc->psy);
	} else {
		tx_write_bits(&sc->tx_buf[0], BIT(5), 1);
	}
}

static void sc_init_target_current(struct sc8547_vooc *sc)
{
	size_t count = 0, i;
	const struct vooc_step *curve = sc_select_curve(sc, &count);
	int vbat = sc->gauge_vbat_mv > 2000 ? sc->gauge_vbat_mv : sc->cp_vbat_mv;

	sc->cur_step_idx = 0;
	for (i = 0; i < count; i++) {
		if (!curve[i].exit_fastchg && vbat <= curve[i].vbat_mv) {
			sc->cur_step_idx = i;
			break;
		}
		sc->cur_step_idx = i;
	}

	sc->target_ibus_100ma = min_t(u8, curve[sc->cur_step_idx].ibus_100ma,
				      RMX3630_MAX_TARGET_100MA);
}

static void sc_handle_ask_current_level(struct sc8547_vooc *sc)
{
	u8 cur;

	if (sc->ask_current_first) {
		sc_init_target_current(sc);
		sc->ask_current_first = false;
	}

	if (sc->adapter_kind == VOOC_ADAPTER_VOOC20) {
		sc->vooc2_next_cmd = VOOC_CMD_GET_BATT_VOL;
		return;
	}

	cur = clamp_t(u8, sc->target_ibus_100ma,
		      RMX3630_MIN_TARGET_100MA, RMX3630_MAX_TARGET_100MA);
	tx_write_bits(&sc->tx_buf[0], BIT(3), (cur >> 6) & 1);
	tx_write_bits(&sc->tx_buf[0], BIT(4), (cur >> 5) & 1);
	tx_write_bits(&sc->tx_buf[0], BIT(5), (cur >> 4) & 1);
	tx_write_bits(&sc->tx_buf[0], BIT(6), (cur >> 3) & 1);
	tx_write_bits(&sc->tx_buf[0], BIT(7), (cur >> 2) & 1);
	tx_write_bits(&sc->tx_buf[1], BIT(0), (cur >> 1) & 1);
	tx_write_bits(&sc->tx_buf[1], BIT(1), (cur >> 0) & 1);
	sc->need_change_curr = 0;

	dev_info(sc->dev, "requested VOOC IBUS=%u00 mA (vbat=%d mV soc=%d%% temp=%d.%dC)\n",
		 cur, sc->gauge_vbat_mv, sc->batt_soc,
		 sc->batt_temp_decic / 10, abs(sc->batt_temp_decic % 10));
}

static void sc_handle_get_batt_vol(struct sc8547_vooc *sc)
{
	int vbat = sc->gauge_vbat_mv > 2000 ? sc->gauge_vbat_mv : sc->cp_vbat_mv;
	u8 low = 0, high = 0;

	if (sc->adapter_kind == VOOC_ADAPTER_VOOC20) {
		u32 enc = vbat > 3391 ? min_t(u32, (vbat - 3392) / 16, 61) : 0;

		low = (sc->fastchg_allow ? 1 : 0) |
		      (((enc >> 5) & 1) << 1) |
		      (((enc >> 4) & 1) << 2) |
		      (((enc >> 3) & 1) << 3) |
		      (((enc >> 2) & 1) << 4);
		high = ((enc & 1) << 1) | ((enc >> 1) & 1);
		sc->vooc2_next_cmd = VOOC_CMD_GET_BATT_VOL;
	} else if (sc->need_change_curr) {
		/* Signal adapter to issue VOOC_CMD_ASK_CURRENT_LEVEL next */
		low = 0x1f;
		high = 0x03;
		sc->need_change_curr--;
	} else {
		int vcalc;
		u32 enc;

		if (sc->adapter_kind == VOOC_ADAPTER_SVOOC) {
			vcalc = (sc->cp_vbus_mv / 2) -
				(sc->cp_vsys_mv - vbat) / 4 -
				(sc->cp_ibus_ma * 75) / 1000;
		} else {
			vcalc = vbat;
		}
		enc = vcalc > VBATT_BASE_MV
			? min_t(u32, (vcalc - VBATT_BASE_MV) / VBATT_STEP_MV, 127)
			: 0;
		low = (((enc >> 6) & 1) << 0) |
		      (((enc >> 5) & 1) << 1) |
		      (((enc >> 4) & 1) << 2) |
		      (((enc >> 3) & 1) << 3) |
		      (((enc >> 2) & 1) << 4);
		high = (((enc >> 1) & 1) << 0) |
		       (((enc >> 0) & 1) << 1);
	}

	tx_write_bits(&sc->tx_buf[0], 0xf8, low);
	tx_write_bits(&sc->tx_buf[1], 0x03, high);
}

/* ---- Threaded IRQ handler (hot path) ---- */

static irqreturn_t sc8547_irq_thread(int irq, void *data)
{
	struct sc8547_vooc *sc = data;
	u16 word = 0;
	u8 mesg = 0;
	bool ap_allow = false;

	mutex_lock(&sc->lock);

	if (sc->state != VOOC_STATE_HANDSHAKING &&
	    sc->state != VOOC_STATE_CHARGING) {
		u8 dummy;

		sc_read_byte(sc, SC8547_REG_0F, &dummy);
		sc_hw_reset_voocphy(sc);
		mutex_unlock(&sc->lock);
		return IRQ_HANDLED;
	}

	if (sc_read_word(sc, SC8547_REG_2E, &word) < 0) {
		mutex_unlock(&sc->lock);
		return IRQ_HANDLED;
	}

	sc->rx_byte = word & 0xff;
	sc->vooc_flag = (word >> 8) & 0xff;

	if (!(sc->vooc_flag & VOOC_FLAG_RXDATA_DONE)) {
		u8 int_flag = 0, conv_stat = 0, reg23 = 0;

		sc_read_byte(sc, SC8547_REG_0F, &int_flag);
		sc_read_byte(sc, SC8547_REG_06, &conv_stat);
		sc_read_byte(sc, SC8547_REG_23, &reg23);
		if (sc->state == VOOC_STATE_HANDSHAKING) {
			dev_dbg(sc->dev, "VOOCPHY irq (no RX): rx=0x%02x flag=0x%02x reg23=0x%02x reg0f=0x%02x reg06=0x%02x\n",
				sc->rx_byte, sc->vooc_flag, reg23, int_flag, conv_stat);
		}
		if ((int_flag & SC8547_FATAL_FAULT_MASK) ||
		    (conv_stat & (SC8547_TSHUT_FLAG | SC8547_PIN_DIAG_FAIL_FLAG))) {
			dev_err(sc->dev, "HW protection tripped: reg0f=0x%02x reg06=0x%02x\n",
				int_flag, conv_stat);
			sc_stop_session_locked(sc, VOOC_STATE_FAULT, "hw_fault");
		}
		mutex_unlock(&sc->lock);
		return IRQ_HANDLED;
	}

	sc->last_rx_time = ktime_get();

	if (!sc->start_valid_frame) {
		if (sc->rx_byte == VOOC_FIRST_FRAME) {
			sc->start_valid_frame = true;
			dev_info(sc->dev, "VOOCPHY first frame 0x%02x received\n",
				 sc->rx_byte);
		} else if (++sc->ignore_frames > VOOC_MAX_IGNORE_FRAMES) {
			sc_stop_session_locked(sc, VOOC_STATE_IDLE, "invalid_first_frame");
			mutex_unlock(&sc->lock);
			return IRQ_HANDLED;
		} else {
			dev_info(sc->dev, "VOOCPHY ignoring pre-frame #%u rx=0x%02x flag=0x%02x\n",
				 sc->ignore_frames, sc->rx_byte, sc->vooc_flag);
			mutex_unlock(&sc->lock);
			return IRQ_HANDLED;
		}
	}

	if (!sc_decode_rx_header(sc, &mesg)) {
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "bad_header");
		mutex_unlock(&sc->lock);
		return IRQ_HANDLED;
	}

	/* Prepare clean TX buffer with reply header */
	sc->tx_buf[0] = sc->vooc_head & 0x07;
	sc->tx_buf[1] = 0x00;

	if (sc->ask_cmd != VOOC_CMD_CHECK_COMMU_PROC &&
	    sc->ask_cmd != VOOC_CMD_TELL_MODEL_PROC &&
	    sc->ask_cmd != VOOC_CMD_ASK_BATT_SYS_PROC)
		sc->ask_cmd = mesg;

	switch (sc->ask_cmd) {
	case VOOC_CMD_ASK_FASTCHG_ORNOT:
		sc_handle_ask_fastchg_ornot(sc);
		ap_allow = !!(sc->tx_buf[0] & BIT(3));
		break;
	case VOOC_CMD_IDENTIFICATION:
		sc_handle_identification(sc);
		break;
	case VOOC_CMD_CHECK_COMMU_PROC:
		sc_handle_check_commu_proc(sc, mesg);
		break;
	case VOOC_CMD_TELL_MODEL:
		sc->model_cnt = 3;
		sc->ask_cmd = VOOC_CMD_TELL_MODEL_PROC;
		tx_write_bits(&sc->tx_buf[0], BIT(4), 1);
		tx_write_bits(&sc->tx_buf[0], BIT(6), 1);
		break;
	case VOOC_CMD_TELL_MODEL_PROC:
		sc_handle_tell_model_proc(sc, mesg);
		break;
	case VOOC_CMD_ASK_BAT_MODEL:
		sc->batt_sys_cnt = BATT_SYS_ROWS + 1;
		sc->ask_cmd = VOOC_CMD_ASK_BATT_SYS_PROC;
		tx_write_bits(&sc->tx_buf[0], 0x78, BATT_SYS_VOL_CUR_PAIR);
		break;
	case VOOC_CMD_ASK_BATT_SYS_PROC:
		sc_handle_ask_batt_sys_proc(sc);
		break;
	case VOOC_CMD_IS_VBUS_OK:
		sc_handle_is_vbus_ok(sc);
		break;
	case VOOC_CMD_ASK_CURRENT_LEVEL:
		sc_handle_ask_current_level(sc);
		break;
	case VOOC_CMD_GET_BATT_VOL:
		sc_handle_get_batt_vol(sc);
		break;
	case VOOC_CMD_TELL_USB_BAD:
		sc_stop_session_locked(sc, VOOC_STATE_FAULT, "usb_bad_connect");
		mutex_unlock(&sc->lock);
		return IRQ_HANDLED;
	case VOOC_CMD_ASK_AP_STATUS:
		break;
	case VOOC_CMD_NULL:
	case VOOC_CMD_RECV_0E:
	case VOOC_CMD_RECV_0F:
	default:
		if (sc->state == VOOC_STATE_HANDSHAKING) {
			sc_stop_session_locked(sc, VOOC_STATE_IDLE, "comm_error");
			mutex_unlock(&sc->lock);
			return IRQ_HANDLED;
		}
		break;
	}

	if (sc->check_commu_cnt)
		sc->check_commu_cnt--;
	else if (sc->model_cnt)
		sc->model_cnt--;
	else if (sc->batt_sys_cnt)
		sc->batt_sys_cnt--;

	sc_send_tx_frame(sc);
	if (sc->state == VOOC_STATE_HANDSHAKING) {
		dev_dbg(sc->dev, "VOOCPHY frame: rx=0x%02x cmd=0x%02x tx=%02x%02x allow=%d\n",
			sc->rx_byte, sc->ask_cmd, sc->tx_buf[1], sc->tx_buf[0],
			ap_allow ? 1 : 0);
	}

	/*
	 * Transition into stage 2 as soon as we reply fastchg_allow=1:
	 * suspend BQ25890H buck into HiZ and program SC8547 for 2:1 or 1:1.
	 */
	if (ap_allow) {
		sc_claim_primary_chg(sc, true);
		if (sc->adapter_kind == VOOC_ADAPTER_SVOOC && sc->ask_bat_model_done) {
			sc->ask_bat_model_done = false;
			sc_write_word(sc, SC8547_REG_31, VOOC_PREDATA_SVOOC);
		} else if (sc->adapter_kind == VOOC_ADAPTER_VOOC30 && sc->ask_bat_model_done) {
			sc->ask_bat_model_done = false;
			sc_write_word(sc, SC8547_REG_31, VOOC_PREDATA_VOOC30);
		} else if (sc->adapter_kind == VOOC_ADAPTER_VOOC20) {
			sc_write_word(sc, SC8547_REG_31, VOOC_PREDATA_VOOC20);
		}
		sc_hw_config_mode(sc);
		mod_delayed_work(system_wq, &sc->monitor_work,
				 msecs_to_jiffies(MONITOR_PERIOD_MS));
	}

	sc->pre_cmd = sc->ask_cmd;
	sc_read_adc(sc);

	mutex_unlock(&sc->lock);
	return IRQ_HANDLED;
}

/* ---- Periodic safety monitor & multistep tapering ---- */

static void sc8547_monitor_work(struct work_struct *work)
{
	struct sc8547_vooc *sc = container_of(work, struct sc8547_vooc,
					      monitor_work.work);
	bool online = false;
	u8 int_flag = 0, conv_stat = 0;
	size_t count = 0;
	const struct vooc_step *curve;
	int full_mv;
	s64 idle_ms;

	mutex_lock(&sc->lock);

	if (sc->state != VOOC_STATE_HANDSHAKING &&
	    sc->state != VOOC_STATE_CHARGING) {
		mutex_unlock(&sc->lock);
		return;
	}

	sc_is_dcp_online(sc, &online);
	if (!online) {
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "unplugged");
		mutex_unlock(&sc->lock);
		return;
	}

	if (!sc->enabled) {
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "disabled_by_user");
		mutex_unlock(&sc->lock);
		return;
	}

	idle_ms = ktime_ms_delta(ktime_get(), sc->last_rx_time);
	if (sc->state == VOOC_STATE_HANDSHAKING && idle_ms > HANDSHAKE_TIMEOUT_MS) {
		if (!sc->reactive_retried && !sc->start_valid_frame) {
			u8 reg23 = 0;

			sc->reactive_retried = true;
			sc->last_rx_time = ktime_get();
			sc_read_byte(sc, SC8547_REG_23, &reg23);
			dev_info(sc->dev, "handshake retry via reactive_voocphy (flag=0x%02x reg23=0x%02x)\n",
				 sc->vooc_flag, reg23);
			sc_hw_reactive_voocphy(sc);
			mod_delayed_work(system_wq, &sc->monitor_work,
					 msecs_to_jiffies(HANDSHAKE_TIMEOUT_MS));
			mutex_unlock(&sc->lock);
			return;
		}
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "handshake_timeout");
		mutex_unlock(&sc->lock);
		return;
	}
	if (sc->state == VOOC_STATE_CHARGING && idle_ms > COMM_WATCHDOG_MS) {
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "comm_timeout");
		mutex_unlock(&sc->lock);
		return;
	}

	/* Check SC8547 hardware protection status */
	sc_read_byte(sc, SC8547_REG_0F, &int_flag);
	sc_read_byte(sc, SC8547_REG_06, &conv_stat);
	if ((int_flag & SC8547_FATAL_FAULT_MASK) ||
	    (conv_stat & (SC8547_TSHUT_FLAG | SC8547_TSHUT_STAT |
			  SC8547_PIN_DIAG_FAIL_FLAG))) {
		dev_err(sc->dev, "monitor fault: reg0f=0x%02x reg06=0x%02x\n",
			int_flag, conv_stat);
		sc_stop_session_locked(sc, VOOC_STATE_FAULT, "hw_fault");
		mutex_unlock(&sc->lock);
		return;
	}

	if (!sc_read_battery_telemetry(sc)) {
		sc_stop_session_locked(sc, VOOC_STATE_FAULT, "no_battery_telemetry");
		mutex_unlock(&sc->lock);
		return;
	}
	sc_read_adc(sc);

	if (sc->cp_ibus_ma > RMX3630_MAX_IBUS_MA) {
		dev_err(sc->dev, "IBUS %d mA exceeded %d mA ceiling\n",
			sc->cp_ibus_ma, RMX3630_MAX_IBUS_MA);
		sc_stop_session_locked(sc, VOOC_STATE_FAULT, "ibus_over_limit");
		mutex_unlock(&sc->lock);
		return;
	}

	if (sc->batt_temp_decic < RMX3630_TEMP_MIN_DECIC ||
	    sc->batt_temp_decic >= RMX3630_TEMP_MAX_DECIC) {
		sc_stop_session_locked(sc, VOOC_STATE_DONE, "temp_out_of_range");
		mutex_unlock(&sc->lock);
		return;
	}

	full_mv = sc_full_voltage_for_temp(sc->batt_temp_decic);
	if (sc->batt_soc >= RMX3630_SOC_MAX || sc->gauge_vbat_mv >= full_mv) {
		sc_stop_session_locked(sc, VOOC_STATE_DONE, "target_reached_cv_handoff");
		mutex_unlock(&sc->lock);
		return;
	}

	/* Step current down along RMX3630 strategy curve as VBAT rises */
	if (sc->state == VOOC_STATE_CHARGING) {
		curve = sc_select_curve(sc, &count);
		if (sc->cur_step_idx >= count)
			sc->cur_step_idx = count - 1;

		if (sc->gauge_vbat_mv >= curve[sc->cur_step_idx].vbat_mv) {
			if (++sc->step_over_cnt >= STEP_DEBOUNCE_TICKS) {
				sc->step_over_cnt = 0;
				if (curve[sc->cur_step_idx].exit_fastchg ||
				    sc->cur_step_idx + 1 >= count) {
					sc_stop_session_locked(sc, VOOC_STATE_DONE,
							       "curve_complete");
					mutex_unlock(&sc->lock);
					return;
				}
				sc->cur_step_idx++;
			}
		} else {
			sc->step_over_cnt = 0;
		}

		{
			u8 want = min_t(u8, curve[sc->cur_step_idx].ibus_100ma,
					RMX3630_MAX_TARGET_100MA);

			if (want != sc->target_ibus_100ma) {
				sc->target_ibus_100ma = want;
				sc->need_change_curr = 5;
			}
		}
	}

	mod_delayed_work(system_wq, &sc->monitor_work,
			 msecs_to_jiffies(MONITOR_PERIOD_MS));
	mutex_unlock(&sc->lock);
}

/* ---- DCP attach/detach detection ---- */

static void sc8547_detect_work(struct work_struct *work)
{
	struct sc8547_vooc *sc = container_of(work, struct sc8547_vooc,
					      detect_work.work);
	bool online = false;

	mutex_lock(&sc->lock);

	if (sc->state != VOOC_STATE_IDLE || sc->attempted_this_plug) {
		mutex_unlock(&sc->lock);
		return;
	}

	if (!sc_is_dcp_online(sc, &online) || !online) {
		mutex_unlock(&sc->lock);
		return;
	}

	if (!sc_fastchg_conditions_ok(sc)) {
		dev_dbg(sc->dev, "skip VOOC handshake (en=%d soc=%d temp=%d vbat=%d)\n",
			sc->enabled, sc->batt_soc, sc->batt_temp_decic, sc->gauge_vbat_mv);
		mutex_unlock(&sc->lock);
		return;
	}

	if (!sc->primary_chg)
		sc->primary_chg = get_charger_by_name("primary_chg");

	sc->attempted_this_plug = true;
	sc->reactive_retried = false;
	sc_reset_protocol_vars(sc);
	sc_hold_ws(sc, true);
	sc_hw_init_voocphy(sc);
	sc->state = VOOC_STATE_HANDSHAKING;
	sc->last_rx_time = ktime_get();

	/* Route D+/D- to SC8547 (GPIO 151 + GPIO 155) and kick hardware VOOC handshake */
	sc_set_dpdm_switch(sc, true);
	usleep_range(5000, 8000);
	{
		u8 r21 = 0, r23 = 0, r30 = 0, r33 = 0, r3a = 0;

		sc_read_byte(sc, SC8547_REG_21, &r21);
		sc_read_byte(sc, SC8547_REG_23, &r23);
		sc_read_byte(sc, SC8547_REG_30, &r30);
		sc_read_byte(sc, SC8547_REG_33, &r33);
		sc_read_byte(sc, SC8547_REG_3A, &r3a);
		dev_info(sc->dev, "started SC8547 VOOCPHY handshake (soc=%d%% vbat=%d mV temp=%d.%dC sw1=%d chid=%d r21=0x%02x r23=0x%02x r30=0x%02x r33=0x%02x r3a=0x%02x)\n",
			 sc->batt_soc, sc->gauge_vbat_mv,
			 sc->batt_temp_decic / 10, abs(sc->batt_temp_decic % 10),
			 sc->switch_gpio ? gpiod_get_value_cansleep(sc->switch_gpio) : -1,
			 sc->chargerid_gpio ? gpiod_get_value_cansleep(sc->chargerid_gpio) : -1,
			 r21, r23, r30, r33, r3a);
	}
	sc_write_byte(sc, SC8547_REG_2B, 0x81);

	mod_delayed_work(system_wq, &sc->monitor_work,
			 msecs_to_jiffies(HANDSHAKE_TIMEOUT_MS));
	mutex_unlock(&sc->lock);
}

static void sc8547_psy_event_work(struct work_struct *work)
{
	struct sc8547_vooc *sc = container_of(work, struct sc8547_vooc,
					      psy_event_work);
	bool online = false;
	bool dcp = sc_is_dcp_online(sc, &online);

	mutex_lock(&sc->lock);
	if (!online) {
		sc->dcp_attached = false;
		sc->attempted_this_plug = false;
		cancel_delayed_work(&sc->detect_work);
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "vbus_removed");
	} else if (dcp && !sc->dcp_attached) {
		sc->dcp_attached = true;
		if (sc->enabled && !sc->attempted_this_plug &&
		    sc->state == VOOC_STATE_IDLE) {
			mod_delayed_work(system_wq, &sc->detect_work,
					 msecs_to_jiffies(HANDSHAKE_DELAY_MS));
		}
	}
	mutex_unlock(&sc->lock);
}

static int sc8547_psy_notifier_cb(struct notifier_block *nb,
				  unsigned long event, void *data)
{
	struct sc8547_vooc *sc = container_of(nb, struct sc8547_vooc, psy_nb);
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc || !psy->desc->name)
		return NOTIFY_OK;

	if (!strcmp(psy->desc->name, "bq2589x"))
		schedule_work(&sc->psy_event_work);

	return NOTIFY_OK;
}

/* ---- Standard power_supply & sysfs telemetry ---- */

static enum power_supply_property sc8547_psy_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static int sc8547_psy_get_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct sc8547_vooc *sc = power_supply_get_drvdata(psy);
	bool active = (sc->state == VOOC_STATE_CHARGING);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = active ? 1 : 0;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = active ? POWER_SUPPLY_STATUS_CHARGING
				     : POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = active ? sc->cp_vbus_mv * 1000 : 0;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = active ? sc->cp_ibus_ma * 1000 : 0;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = (active && sc->adapter_kind == VOOC_ADAPTER_SVOOC)
			      ? 10000000 : 5000000;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = active ? (int)sc->target_ibus_100ma * 100000 : 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static const char *vooc_state_str(enum vooc_state st)
{
	switch (st) {
	case VOOC_STATE_HANDSHAKING:
		return "handshaking";
	case VOOC_STATE_CHARGING:
		return "charging";
	case VOOC_STATE_DONE:
		return "done";
	case VOOC_STATE_FAULT:
		return "fault";
	default:
		return "idle";
	}
}

static const char *vooc_kind_str(enum vooc_adapter_kind kind)
{
	switch (kind) {
	case VOOC_ADAPTER_SVOOC:
		return "svooc";
	case VOOC_ADAPTER_VOOC30:
		return "vooc30";
	case VOOC_ADAPTER_VOOC20:
		return "vooc20";
	default:
		return "none";
	}
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct sc8547_vooc *sc = dev_get_drvdata(dev);

	return sysfs_emit(buf,
			  "state=%s adapter=%s model=0x%02x vbus=%dmV ibus=%dmA vbat=%dmV target=%dmA\n",
			  vooc_state_str(sc->state),
			  vooc_kind_str(sc->adapter_kind),
			  sc->adapter_model,
			  sc->cp_vbus_mv, sc->cp_ibus_ma,
			  sc->cp_vbat_mv, sc->target_ibus_100ma * 100);
}
static DEVICE_ATTR_RO(status);

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct sc8547_vooc *sc = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", sc->enabled ? 1 : 0);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct sc8547_vooc *sc = dev_get_drvdata(dev);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	mutex_lock(&sc->lock);
	sc->enabled = val;
	if (!val) {
		cancel_delayed_work(&sc->detect_work);
		sc_stop_session_locked(sc, VOOC_STATE_IDLE, "sysfs_disable");
	} else {
		sc->attempted_this_plug = false;
		if (sc->dcp_attached && sc->state == VOOC_STATE_IDLE)
			mod_delayed_work(system_wq, &sc->detect_work,
					 msecs_to_jiffies(200));
	}
	mutex_unlock(&sc->lock);
	return count;
}
static DEVICE_ATTR_RW(enable);

static struct attribute *sc8547_attrs[] = {
	&dev_attr_status.attr,
	&dev_attr_enable.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sc8547);

/* ---- I2C driver lifecycle ---- */

static int sc8547_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = { };
	struct sc8547_vooc *sc;
	u8 reg07 = 0;
	int ret;

	sc = devm_kzalloc(dev, sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;

	sc->dev = dev;
	sc->client = client;
	sc->enabled = true;
	mutex_init(&sc->lock);
	mutex_init(&sc->i2c_lock);
	INIT_DELAYED_WORK(&sc->detect_work, sc8547_detect_work);
	INIT_DELAYED_WORK(&sc->monitor_work, sc8547_monitor_work);
	INIT_WORK(&sc->psy_event_work, sc8547_psy_event_work);
	i2c_set_clientdata(client, sc);

	ret = sc_read_byte(sc, SC8547_REG_07, &reg07);
	if (ret < 0)
		return dev_err_probe(dev, ret, "SC8547 I2C probe failed\n");

	sc_read_byte(sc, SC8547_REG_36, &sc->chip_id);

	sc->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(sc->pinctrl)) {
		sc->sw_active = pinctrl_lookup_state(sc->pinctrl, "switch_active");
		sc->sw_sleep = pinctrl_lookup_state(sc->pinctrl, "switch_sleep");
		sc->chid_active = pinctrl_lookup_state(sc->pinctrl, "chargerid_active");
		sc->chid_sleep = pinctrl_lookup_state(sc->pinctrl, "chargerid_sleep");
		sc->irq_active = pinctrl_lookup_state(sc->pinctrl, "irq_active");
		sc->irq_sleep = pinctrl_lookup_state(sc->pinctrl, "irq_sleep");
		if (!IS_ERR_OR_NULL(sc->irq_active))
			pinctrl_select_state(sc->pinctrl, sc->irq_active);
	} else {
		sc->pinctrl = NULL;
	}

	sc->chargerid_legacy_gpio = -EINVAL;
	sc->switch_gpio = devm_gpiod_get_optional(dev, "switch1", GPIOD_OUT_LOW);
	if (IS_ERR(sc->switch_gpio))
		return dev_err_probe(dev, PTR_ERR(sc->switch_gpio),
				     "failed to get switch1 GPIO\n");

	sc->chargerid_gpio = devm_gpiod_get_optional(dev, "chargerid-switch",
						     GPIOD_OUT_LOW);
	if (IS_ERR(sc->chargerid_gpio))
		return dev_err_probe(dev, PTR_ERR(sc->chargerid_gpio),
				     "failed to get chargerid-switch GPIO\n");
	if (!sc->chargerid_gpio && sc->switch_gpio) {
		int chid_num = desc_to_gpio(sc->switch_gpio) - 4;

		if (chid_num >= 0 &&
		    !gpio_request_one(chid_num, GPIOF_OUT_INIT_LOW,
				      "sc8547-chargerid-sw")) {
			sc->chargerid_legacy_gpio = chid_num;
			sc->chargerid_gpio = gpio_to_desc(chid_num);
			dev_info(dev, "acquired RMX3630 chargerid switch GPIO %d (offset 151)\n",
				 chid_num);
		} else {
			dev_warn(dev, "could not acquire chargerid switch GPIO %d\n",
				 chid_num);
		}
	}

	/* Ensure normal USB path & safe SC8547 defaults on boot */
	sc_set_dpdm_switch(sc, false);
	sc_hw_reset_voocphy(sc);
	sc_init_device(sc);

	sc->psy_desc.name = "sc8547-voocphy";
	sc->psy_desc.type = POWER_SUPPLY_TYPE_USB_DCP;
	sc->psy_desc.properties = sc8547_psy_props;
	sc->psy_desc.num_properties = ARRAY_SIZE(sc8547_psy_props);
	sc->psy_desc.get_property = sc8547_psy_get_prop;

	psy_cfg.drv_data = sc;
	psy_cfg.fwnode = dev_fwnode(dev);
	psy_cfg.no_wakeup_source = true;
	sc->psy = devm_power_supply_register(dev, &sc->psy_desc, &psy_cfg);
	if (IS_ERR(sc->psy))
		return dev_err_probe(dev, PTR_ERR(sc->psy),
				     "failed to register sc8547-voocphy psy\n");

	sc->ws = wakeup_source_register(dev, "sc8547_voocphy");

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing SC8547 IRQ\n");

	ret = devm_request_threaded_irq(dev, client->irq, NULL,
					sc8547_irq_thread,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					"sc8547_voocphy", sc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ %d\n",
				     client->irq);
	enable_irq_wake(client->irq);

	sc->psy_nb.notifier_call = sc8547_psy_notifier_cb;
	ret = power_supply_reg_notifier(&sc->psy_nb);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register psy notifier\n");

	/* Check if already plugged into a DCP charger at boot */
	schedule_work(&sc->psy_event_work);

	dev_info(dev, "detected %s (id=0x%02x reg07=0x%02x irq=%d)\n",
		 sc->chip_id == SC8547A_DEVICE_ID ? "SC8547A" : "SC8547",
		 sc->chip_id, reg07, client->irq);
	return 0;
}

static void sc8547_remove(struct i2c_client *client)
{
	struct sc8547_vooc *sc = i2c_get_clientdata(client);

	power_supply_unreg_notifier(&sc->psy_nb);
	disable_irq_wake(client->irq);
	cancel_work_sync(&sc->psy_event_work);
	cancel_delayed_work_sync(&sc->detect_work);
	cancel_delayed_work_sync(&sc->monitor_work);

	mutex_lock(&sc->lock);
	sc_stop_session_locked(sc, VOOC_STATE_IDLE, "driver_remove");
	mutex_unlock(&sc->lock);
	if (sc->chargerid_legacy_gpio >= 0) {
		gpio_free(sc->chargerid_legacy_gpio);
		sc->chargerid_legacy_gpio = -EINVAL;
		sc->chargerid_gpio = NULL;
	}
	wakeup_source_unregister(sc->ws);
}

static void sc8547_shutdown(struct i2c_client *client)
{
	struct sc8547_vooc *sc = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&sc->detect_work);
	cancel_delayed_work_sync(&sc->monitor_work);

	mutex_lock(&sc->lock);
	sc_stop_session_locked(sc, VOOC_STATE_IDLE, "shutdown");
	mutex_unlock(&sc->lock);
}

static const struct of_device_id sc8547_of_match[] = {
	{ .compatible = "sc,sc8547-master" },
	{ .compatible = "sc,sc8547" },
	{ }
};
MODULE_DEVICE_TABLE(of, sc8547_of_match);

static const struct i2c_device_id sc8547_id[] = {
	{ "sc8547", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sc8547_id);

static struct i2c_driver sc8547_driver = {
	.probe = sc8547_probe,
	.remove = sc8547_remove,
	.shutdown = sc8547_shutdown,
	.id_table = sc8547_id,
	.driver = {
		.name = "sc8547_voocphy",
		.of_match_table = sc8547_of_match,
		.dev_groups = sc8547_groups,
	},
};
module_i2c_driver(sc8547_driver);

MODULE_DESCRIPTION("Southchip SC8547/SC8547A VOOCPHY Charge Pump Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
