// SPDX-License-Identifier: GPL-2.0
/*
 * TI BQ25890H / SouthChip SC89890H Switching Battery Charger Driver
 * Clean Linux 6.18 GKI DDK driver (power_supply + MTK charger_class)
 * for realme 10 4G (RMX3630 / MT6789).
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

#include "charger_class.h"

#define BQ2589X_REG_00		0x00 /* HIZ / EN_ILIM / IINLIM */
#define BQ2589X_REG_02		0x02 /* ADC / HVDCP / DPDM */
#define BQ2589X_REG_03		0x03 /* WDT_RST / OTG / CHG_CFG / SYS_MIN */
#define BQ2589X_REG_04		0x04 /* ICHG */
#define BQ2589X_REG_05		0x05 /* IPRECHG / ITERM */
#define BQ2589X_REG_06		0x06 /* VREG / BATLOWV / VRECHG */
#define BQ2589X_REG_07		0x07 /* EN_TERM / WDT / EN_TIMER */
#define BQ2589X_REG_0A		0x0a /* BOOSTV / BOOST_LIM */
#define BQ2589X_REG_0B		0x0b /* VBUS_STAT / CHRG_STAT / PG_STAT */
#define BQ2589X_REG_0C		0x0c /* FAULT */
#define BQ2589X_REG_0D		0x0d /* FORCE_VINDPM / VINDPM */
#define BQ2589X_REG_0E		0x0e /* BATV ADC */
#define BQ2589X_REG_11		0x11 /* VBUS_GD / VBUSV ADC */
#define BQ2589X_REG_14		0x14 /* RESET / PN / REV */

#define BQ_PN_BQ25890H		0x03
#define BQ_PN_SC89890H		0x04

#define VBUS_TYPE_NONE		0
#define VBUS_TYPE_SDP		1
#define VBUS_TYPE_CDP		2
#define VBUS_TYPE_DCP		3
#define VBUS_TYPE_HVDCP		4
#define VBUS_TYPE_UNKNOWN	5
#define VBUS_TYPE_NON_STD	6
#define VBUS_TYPE_OTG		7

struct bq2589x_chg {
	struct device *dev;
	struct i2c_client *client;
	struct mutex lock;
	struct charger_device *chg_dev;
	struct power_supply *psy;
	struct power_supply_desc psy_desc;
	struct delayed_work irq_work;

	u8 part_no;
	u8 revision;
	bool is_sc89890h;
	bool online;
	bool direct_chg_active;
	bool suspended;
	bool irq_pending;
	int psy_type;
	int usb_type;
	u32 input_limit_ua;
	u32 ichg_ua;
	u32 vreg_uv;
	u32 iterm_ua;
	u32 mivr_uv;
};

static int bq_read_byte(struct bq2589x_chg *bq, u8 reg, u8 *val)
{
	int ret = i2c_smbus_read_byte_data(bq->client, reg);

	if (ret < 0)
		return ret;
	*val = (u8)ret;
	return 0;
}

static int bq_write_byte(struct bq2589x_chg *bq, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(bq->client, reg, val);
}

static int bq_update_bits(struct bq2589x_chg *bq, u8 reg, u8 mask, u8 val)
{
	u8 cur;
	int ret;

	mutex_lock(&bq->lock);
	ret = bq_read_byte(bq, reg, &cur);
	if (!ret) {
		u8 next = (cur & ~mask) | (val & mask);

		if (next != cur)
			ret = bq_write_byte(bq, reg, next);
	}
	mutex_unlock(&bq->lock);
	return ret;
}

static int bq_set_ichg_ua(struct bq2589x_chg *bq, u32 ua)
{
	u32 ma = ua / 1000;
	u32 step = bq->is_sc89890h ? 60 : 64;
	u8 reg = (u8)clamp_t(u32, ma / step, 0, 0x7f);

	bq->ichg_ua = reg * step * 1000;
	return bq_update_bits(bq, BQ2589X_REG_04, 0x7f, reg);
}

static int bq_get_ichg_ua(struct bq2589x_chg *bq, u32 *ua)
{
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_04, &val);

	if (ret)
		return ret;
	*ua = (u32)(val & 0x7f) * (bq->is_sc89890h ? 60 : 64) * 1000;
	return 0;
}

static int bq_set_iinlim_ua(struct bq2589x_chg *bq, u32 ua)
{
	u32 ma = ua / 1000;
	u8 reg = ma <= 100 ? 0 : (u8)clamp_t(u32, (ma - 100) / 50, 0, 0x3f);

	bq->input_limit_ua = (100 + reg * 50) * 1000;
	return bq_update_bits(bq, BQ2589X_REG_00, 0x3f, reg);
}

static int bq_get_iinlim_ua(struct bq2589x_chg *bq, u32 *ua)
{
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_00, &val);

	if (ret)
		return ret;
	*ua = (100 + (u32)(val & 0x3f) * 50) * 1000;
	return 0;
}

static int bq_set_vreg_uv(struct bq2589x_chg *bq, u32 uv)
{
	u32 mv = uv / 1000;
	u8 reg = mv <= 3840 ? 0 : (u8)clamp_t(u32, (mv - 3840) / 16, 0, 0x3f);

	bq->vreg_uv = (3840 + reg * 16) * 1000;
	return bq_update_bits(bq, BQ2589X_REG_06, 0xfc, reg << 2);
}

static int bq_get_vreg_uv(struct bq2589x_chg *bq, u32 *uv)
{
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_06, &val);

	if (ret)
		return ret;
	*uv = (3840 + (u32)((val & 0xfc) >> 2) * 16) * 1000;
	return 0;
}

static int bq_set_iterm_ua(struct bq2589x_chg *bq, u32 ua)
{
	u32 ma = ua / 1000;
	u32 base = bq->is_sc89890h ? 30 : 64;
	u32 step = bq->is_sc89890h ? 60 : 64;
	u8 reg = ma <= base ? 0 : (u8)clamp_t(u32, (ma - base) / step, 0, 0x0f);

	bq->iterm_ua = (base + reg * step) * 1000;
	return bq_update_bits(bq, BQ2589X_REG_05, 0x0f, reg);
}

static int bq_get_iterm_ua(struct bq2589x_chg *bq, u32 *ua)
{
	u8 val;
	u32 base = bq->is_sc89890h ? 30 : 64;
	u32 step = bq->is_sc89890h ? 60 : 64;
	int ret = bq_read_byte(bq, BQ2589X_REG_05, &val);

	if (ret)
		return ret;
	*ua = (base + (u32)(val & 0x0f) * step) * 1000;
	return 0;
}

static int bq_set_mivr_uv(struct bq2589x_chg *bq, u32 uv)
{
	u32 mv = uv / 1000;
	u8 reg = mv <= 2600 ? 0 : (u8)clamp_t(u32, (mv - 2600) / 100, 0, 0x7f);

	bq->mivr_uv = (2600 + reg * 100) * 1000;
	return bq_update_bits(bq, BQ2589X_REG_0D, 0xff, 0x80 | reg);
}

static int bq_get_mivr_uv(struct bq2589x_chg *bq, u32 *uv)
{
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_0D, &val);

	if (ret)
		return ret;
	*uv = (2600 + (u32)(val & 0x7f) * 100) * 1000;
	return 0;
}

static void bq_update_status(struct bq2589x_chg *bq)
{
	u8 stat = 0;
	u8 vbus_type;
	bool online;
	int psy_type = POWER_SUPPLY_TYPE_UNKNOWN;
	int usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;

	if (bq_read_byte(bq, BQ2589X_REG_0B, &stat))
		return;

	vbus_type = (stat >> 5) & 0x07;
	/*
	 * Use real-time PG_STAT (REG_0B BIT(2)) rather than REG_11 VBUS_GD:
	 * VBUS_GD only refreshes on the 1Hz ADC tick and stays high for up to
	 * 1s after unplug, causing CHRDET/INT unplug events to be ignored.
	 */
	online = !!(stat & BIT(2));
	if (vbus_type == VBUS_TYPE_OTG)
		online = false;

	if (online && bq->direct_chg_active &&
	    bq->usb_type == POWER_SUPPLY_USB_TYPE_DCP) {
		psy_type = bq->psy_type;
		usb_type = bq->usb_type;
	} else if (online) {
		switch (vbus_type) {
		case VBUS_TYPE_SDP:
			psy_type = POWER_SUPPLY_TYPE_USB;
			usb_type = POWER_SUPPLY_USB_TYPE_SDP;
			break;
		case VBUS_TYPE_CDP:
			psy_type = POWER_SUPPLY_TYPE_USB_CDP;
			usb_type = POWER_SUPPLY_USB_TYPE_CDP;
			break;
		case VBUS_TYPE_DCP:
		case VBUS_TYPE_HVDCP:
		case VBUS_TYPE_NON_STD:
			psy_type = POWER_SUPPLY_TYPE_USB_DCP;
			usb_type = POWER_SUPPLY_USB_TYPE_DCP;
			break;
		default:
			psy_type = POWER_SUPPLY_TYPE_USB;
			usb_type = POWER_SUPPLY_USB_TYPE_SDP;
			break;
		}
	}

	if (bq->online != online || bq->usb_type != usb_type ||
	    bq->psy_type != psy_type) {
		bq->online = online;
		bq->psy_type = psy_type;
		bq->usb_type = usb_type;
		bq->psy_desc.type = online ? psy_type : POWER_SUPPLY_TYPE_USB;
		if (bq->psy)
			power_supply_changed(bq->psy);
	}
}

static void bq_irq_work_fn(struct work_struct *work)
{
	struct bq2589x_chg *bq = container_of(work, struct bq2589x_chg,
					      irq_work.work);
	u8 fault = 0;

	if (READ_ONCE(bq->suspended)) {
		bq->irq_pending = true;
		return;
	}

	bq_read_byte(bq, BQ2589X_REG_0C, &fault);
	bq_update_status(bq);
}

static irqreturn_t bq_irq_handler(int irq, void *data)
{
	struct bq2589x_chg *bq = data;
	u8 stat = 0, fault = 0;

	pm_wakeup_event(bq->dev, 2000);
	if (READ_ONCE(bq->suspended)) {
		bq->irq_pending = true;
		return IRQ_HANDLED;
	}

	if (!bq_read_byte(bq, BQ2589X_REG_0B, &stat) && !(stat & BIT(2))) {
		cancel_delayed_work(&bq->irq_work);
		bq_read_byte(bq, BQ2589X_REG_0C, &fault);
		bq_update_status(bq);
		return IRQ_HANDLED;
	}

	mod_delayed_work(system_wq, &bq->irq_work, msecs_to_jiffies(100));
	return IRQ_HANDLED;
}

/* ---- MediaTek charger_class ops ---- */

static int bq_op_enable(struct charger_device *chg_dev, bool en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	if (en && bq->direct_chg_active)
		return 0;

	return bq_update_bits(bq, BQ2589X_REG_03, BIT(4), en ? BIT(4) : 0);
}

static int bq_op_enable_hz(struct charger_device *chg_dev, bool en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	if (!en && bq->direct_chg_active)
		return 0;

	return bq_update_bits(bq, BQ2589X_REG_00, BIT(7), en ? BIT(7) : 0);
}

static int bq_op_enable_direct_charging(struct charger_device *chg_dev, bool en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	int ret;

	if (en) {
		bq->direct_chg_active = true;
		/* Suspend buck charging and put input FET in HiZ during VOOC/SVOOC */
		ret = bq_update_bits(bq, BQ2589X_REG_03, BIT(4), 0);
		if (!ret)
			ret = bq_update_bits(bq, BQ2589X_REG_00, BIT(7), BIT(7));
	} else {
		bq->direct_chg_active = false;
		ret = bq_update_bits(bq, BQ2589X_REG_00, BIT(7), 0);
		if (bq->input_limit_ua)
			bq_set_iinlim_ua(bq, bq->input_limit_ua);
		if (bq->ichg_ua)
			bq_set_ichg_ua(bq, bq->ichg_ua);
		bq_update_status(bq);
		if (bq->online)
			bq_update_bits(bq, BQ2589X_REG_03, BIT(4), BIT(4));
	}

	if (bq->psy)
		power_supply_changed(bq->psy);
	return ret;
}

static int bq_op_is_enabled(struct charger_device *chg_dev, bool *en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_03, &val);

	if (!ret)
		*en = !!(val & BIT(4));
	return ret;
}

static int bq_op_is_charging_done(struct charger_device *chg_dev, bool *done)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_0B, &val);

	if (!ret)
		*done = (((val >> 3) & 0x03) == 3);
	return ret;
}

static int bq_op_plug_in(struct charger_device *chg_dev)
{
	return bq_op_enable(chg_dev, true);
}

static int bq_op_plug_out(struct charger_device *chg_dev)
{
	return bq_op_enable(chg_dev, false);
}

static int bq_op_get_ichg(struct charger_device *chg_dev, u32 *ua)
{
	return bq_get_ichg_ua(dev_get_drvdata(&chg_dev->dev), ua);
}

static int bq_op_set_ichg(struct charger_device *chg_dev, u32 ua)
{
	return bq_set_ichg_ua(dev_get_drvdata(&chg_dev->dev), ua);
}

static int bq_op_get_cv(struct charger_device *chg_dev, u32 *uv)
{
	return bq_get_vreg_uv(dev_get_drvdata(&chg_dev->dev), uv);
}

static int bq_op_set_cv(struct charger_device *chg_dev, u32 uv)
{
	return bq_set_vreg_uv(dev_get_drvdata(&chg_dev->dev), uv);
}

static int bq_op_get_iinlim(struct charger_device *chg_dev, u32 *ua)
{
	return bq_get_iinlim_ua(dev_get_drvdata(&chg_dev->dev), ua);
}

static int bq_op_set_iinlim(struct charger_device *chg_dev, u32 ua)
{
	return bq_set_iinlim_ua(dev_get_drvdata(&chg_dev->dev), ua);
}

static int bq_op_get_eoc(struct charger_device *chg_dev, u32 *ua)
{
	return bq_get_iterm_ua(dev_get_drvdata(&chg_dev->dev), ua);
}

static int bq_op_set_eoc(struct charger_device *chg_dev, u32 ua)
{
	return bq_set_iterm_ua(dev_get_drvdata(&chg_dev->dev), ua);
}

static int bq_op_set_mivr(struct charger_device *chg_dev, u32 uv)
{
	return bq_set_mivr_uv(dev_get_drvdata(&chg_dev->dev), uv);
}

static int bq_op_get_mivr(struct charger_device *chg_dev, u32 *uv)
{
	return bq_get_mivr_uv(dev_get_drvdata(&chg_dev->dev), uv);
}

static int bq_op_kick_wdt(struct charger_device *chg_dev)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	return bq_update_bits(bq, BQ2589X_REG_03, BIT(6), BIT(6));
}

static int bq_op_enable_term(struct charger_device *chg_dev, bool en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	return bq_update_bits(bq, BQ2589X_REG_07, BIT(7), en ? BIT(7) : 0);
}

static int bq_op_enable_safety_timer(struct charger_device *chg_dev, bool en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	return bq_update_bits(bq, BQ2589X_REG_07, BIT(3), en ? BIT(3) : 0);
}

static int bq_op_is_safety_timer_enabled(struct charger_device *chg_dev, bool *en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	u8 val;
	int ret = bq_read_byte(bq, BQ2589X_REG_07, &val);

	if (!ret)
		*en = !!(val & BIT(3));
	return ret;
}

static int bq_op_enable_otg(struct charger_device *chg_dev, bool en)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	return bq_update_bits(bq, BQ2589X_REG_03, BIT(5), en ? BIT(5) : 0);
}

static int bq_op_set_boost_ilim(struct charger_device *chg_dev, u32 ua)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	u8 code = ua >= 1600000 ? 0x04 : ua >= 1100000 ? 0x02 : 0x00;

	return bq_update_bits(bq, BQ2589X_REG_0A, 0x07, code);
}

static int bq_op_dump_registers(struct charger_device *chg_dev)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	u8 reg, val;

	for (reg = 0; reg <= BQ2589X_REG_14; reg++) {
		if (!bq_read_byte(bq, reg, &val))
			dev_dbg(bq->dev, "reg[0x%02x]=0x%02x\n", reg, val);
	}
	return 0;
}

static int bq_op_get_vbus_adc(struct charger_device *chg_dev, u32 *vbus)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);
	u8 reg = 0;
	int ret = bq_read_byte(bq, BQ2589X_REG_11, &reg);

	if (ret)
		return ret;
	*vbus = (reg & BIT(7)) ? (2600 + (u32)(reg & 0x7f) * 100) * 1000 : 0;
	return 0;
}

static int bq_op_event(struct charger_device *chg_dev, u32 event, u32 args)
{
	struct bq2589x_chg *bq = dev_get_drvdata(&chg_dev->dev);

	if (bq->psy)
		power_supply_changed(bq->psy);
	return 0;
}

static const struct charger_ops bq2589x_chg_ops = {
	.enable = bq_op_enable,
	.is_enabled = bq_op_is_enabled,
	.is_charging_done = bq_op_is_charging_done,
	.plug_in = bq_op_plug_in,
	.plug_out = bq_op_plug_out,
	.enable_hz = bq_op_enable_hz,
	.enable_direct_charging = bq_op_enable_direct_charging,
	.get_charging_current = bq_op_get_ichg,
	.set_charging_current = bq_op_set_ichg,
	.get_constant_voltage = bq_op_get_cv,
	.set_constant_voltage = bq_op_set_cv,
	.get_input_current = bq_op_get_iinlim,
	.set_input_current = bq_op_set_iinlim,
	.get_eoc_current = bq_op_get_eoc,
	.set_eoc_current = bq_op_set_eoc,
	.set_mivr = bq_op_set_mivr,
	.get_mivr = bq_op_get_mivr,
	.kick_wdt = bq_op_kick_wdt,
	.enable_termination = bq_op_enable_term,
	.enable_safety_timer = bq_op_enable_safety_timer,
	.is_safety_timer_enabled = bq_op_is_safety_timer_enabled,
	.enable_otg = bq_op_enable_otg,
	.set_boost_current_limit = bq_op_set_boost_ilim,
	.get_vbus_adc = bq_op_get_vbus_adc,
	.dump_registers = bq_op_dump_registers,
	.event = bq_op_event,
};

static const struct charger_properties bq2589x_chg_props = {
	.alias_name = "bq2589x",
};

/* ---- Standard Linux power_supply ---- */

static enum power_supply_property bq_psy_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_TYPE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static int bq_psy_get_prop(struct power_supply *psy,
			   enum power_supply_property psp,
			   union power_supply_propval *val)
{
	struct bq2589x_chg *bq = power_supply_get_drvdata(psy);
	u8 reg = 0;
	u32 tmp = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_PRESENT:
		bq_update_status(bq);
		val->intval = bq->online ? 1 : 0;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		if (bq->direct_chg_active && bq->online) {
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			return 0;
		}
		if (bq_read_byte(bq, BQ2589X_REG_0B, &reg))
			return -EIO;
		switch ((reg >> 3) & 0x03) {
		case 1:
		case 2:
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case 3:
			val->intval = POWER_SUPPLY_STATUS_FULL;
			break;
		default:
			val->intval = bq->online ? POWER_SUPPLY_STATUS_NOT_CHARGING
						 : POWER_SUPPLY_STATUS_DISCHARGING;
			break;
		}
		return 0;
	case POWER_SUPPLY_PROP_TYPE:
		val->intval = bq->online ? bq->psy_type : POWER_SUPPLY_TYPE_UNKNOWN;
		return 0;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = bq->usb_type;
		return 0;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		if (bq_get_iinlim_ua(bq, &tmp))
			return -EIO;
		val->intval = (int)tmp;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		if (bq_get_ichg_ua(bq, &tmp))
			return -EIO;
		val->intval = (int)tmp;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		if (bq_get_vreg_uv(bq, &tmp))
			return -EIO;
		val->intval = (int)tmp;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		if (bq_get_iterm_ua(bq, &tmp))
			return -EIO;
		val->intval = (int)tmp;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (bq_read_byte(bq, BQ2589X_REG_11, &reg))
			return -EIO;
		val->intval = (reg & BIT(7)) ? (2600 + (reg & 0x7f) * 100) * 1000 : 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static int bq_psy_set_prop(struct power_supply *psy,
			   enum power_supply_property psp,
			   const union power_supply_propval *val)
{
	struct bq2589x_chg *bq = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		if (val->intval) {
			if (!bq->direct_chg_active &&
			    (!bq->online ||
			     bq->usb_type == POWER_SUPPLY_USB_TYPE_UNKNOWN)) {
				/* Trigger BC1.2/HVDCP detection on VBUS attach */
				bq_update_bits(bq, BQ2589X_REG_02, BIT(1), BIT(1));
				mod_delayed_work(system_wq, &bq->irq_work,
						 msecs_to_jiffies(250));
			} else {
				bq_update_status(bq);
				if (bq->psy)
					power_supply_changed(bq->psy);
			}
		} else {
			bq_update_status(bq);
			if (bq->online)
				mod_delayed_work(system_wq, &bq->irq_work,
						 msecs_to_jiffies(30));
		}
		return 0;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return bq_set_iinlim_ua(bq, (u32)max(val->intval, 100000));
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		return bq_set_ichg_ua(bq, (u32)max(val->intval, 0));
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		return bq_set_vreg_uv(bq, (u32)max(val->intval, 3840000));
	default:
		return -EINVAL;
	}
}

static int bq_psy_is_writeable(struct power_supply *psy,
			       enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_ONLINE ||
	       psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT ||
	       psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT ||
	       psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE;
}

static char *bq2589x_supplied_to[] = {
	"mtk-master-charger",
	"battery",
};

static int bq2589x_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = { };
	struct bq2589x_chg *bq;
	const char *chg_name = "primary_chg";
	u8 id = 0;
	u32 vlim = 4400, iterm = 250;
	int ret;

	bq = devm_kzalloc(dev, sizeof(*bq), GFP_KERNEL);
	if (!bq)
		return -ENOMEM;

	bq->dev = dev;
	bq->client = client;
	mutex_init(&bq->lock);
	INIT_DELAYED_WORK(&bq->irq_work, bq_irq_work_fn);
	i2c_set_clientdata(client, bq);

	ret = bq_read_byte(bq, BQ2589X_REG_14, &id);
	if (ret < 0)
		return dev_err_probe(dev, ret, "bq2589x i2c read failed\n");

	bq->part_no = (id >> 3) & 0x07;
	bq->revision = id & 0x03;
	bq->is_sc89890h = (bq->part_no == BQ_PN_SC89890H);

	of_property_read_string(dev->of_node, "charger_name", &chg_name);
	of_property_read_u32(dev->of_node, "ti,bq2589x,usb-vlim", &vlim);
	of_property_read_u32(dev->of_node, "ti,bq2589x,termination-current", &iterm);

	/* Disable ILIM pin clamp & disable HW WDT auto-reset until framework kicks */
	bq_update_bits(bq, BQ2589X_REG_00, BIT(6), 0);
	bq_update_bits(bq, BQ2589X_REG_07, 0x30, 0x00);
	/*
	 * Enable 1Hz continuous ADC and auto BC1.2 DPDM, but keep HVDCP/MaxCharge
	 * disabled (matching stock RMX3630): otherwise BQ25890H negotiates 9V QC
	 * on SuperVOOC bricks and drops VBUS when D+/D- switches to SC8547.
	 */
	bq_update_bits(bq, BQ2589X_REG_02,
		       BIT(6) | BIT(3) | BIT(2) | BIT(0),
		       BIT(6) | BIT(0));
	device_init_wakeup(dev, true);
	bq_set_mivr_uv(bq, vlim * 1000);
	bq_set_iterm_ua(bq, iterm * 1000);

	bq->psy_desc.name = "bq2589x";
	bq->psy_desc.type = POWER_SUPPLY_TYPE_USB;
	bq->psy_desc.properties = bq_psy_props;
	bq->psy_desc.num_properties = ARRAY_SIZE(bq_psy_props);
	bq->psy_desc.get_property = bq_psy_get_prop;
	bq->psy_desc.set_property = bq_psy_set_prop;
	bq->psy_desc.property_is_writeable = bq_psy_is_writeable;
	bq->psy_desc.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
				 BIT(POWER_SUPPLY_USB_TYPE_SDP) |
				 BIT(POWER_SUPPLY_USB_TYPE_CDP) |
				 BIT(POWER_SUPPLY_USB_TYPE_DCP);

	psy_cfg.drv_data = bq;
	psy_cfg.fwnode = dev_fwnode(dev);
	psy_cfg.supplied_to = bq2589x_supplied_to;
	psy_cfg.num_supplicants = ARRAY_SIZE(bq2589x_supplied_to);
	bq->psy = devm_power_supply_register(dev, &bq->psy_desc, &psy_cfg);
	if (IS_ERR(bq->psy))
		return dev_err_probe(dev, PTR_ERR(bq->psy),
				     "failed to register bq2589x psy\n");

	bq->chg_dev = charger_device_register(chg_name, dev, bq,
					      &bq2589x_chg_ops,
					      &bq2589x_chg_props);
	if (IS_ERR(bq->chg_dev))
		return dev_err_probe(dev, PTR_ERR(bq->chg_dev),
				     "failed to register charger_device %s\n",
				     chg_name);

	bq_update_status(bq);

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						bq_irq_handler,
						IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
						"bq2589x_irq", bq);
		if (ret)
			dev_warn(dev, "irq %d request failed: %d\n", client->irq, ret);
		else
			enable_irq_wake(client->irq);
	}

	dev_info(dev, "detected %s (pn=0x%x rev=%u) as %s (online=%d usb_type=%d)\n",
		 bq->is_sc89890h ? "SC89890H" : "BQ25890H",
		 bq->part_no, bq->revision, chg_name, bq->online, bq->usb_type);
	return 0;
}

static void bq2589x_remove(struct i2c_client *client)
{
	struct bq2589x_chg *bq = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&bq->irq_work);
	if (!IS_ERR_OR_NULL(bq->chg_dev))
		charger_device_unregister(bq->chg_dev);
}

static const struct of_device_id bq2589x_of_match[] = {
	{ .compatible = "ti,bq25890h" },
	{ .compatible = "ti,bq2589x" },
	{ }
};
MODULE_DEVICE_TABLE(of, bq2589x_of_match);

static const struct i2c_device_id bq2589x_id[] = {
	{ "bq25890h", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, bq2589x_id);

static int bq2589x_suspend(struct device *dev)
{
	struct bq2589x_chg *bq = dev_get_drvdata(dev);

	WRITE_ONCE(bq->suspended, true);
	return 0;
}

static int bq2589x_resume(struct device *dev)
{
	struct bq2589x_chg *bq = dev_get_drvdata(dev);

	WRITE_ONCE(bq->suspended, false);
	if (bq->irq_pending) {
		bq->irq_pending = false;
		mod_delayed_work(system_wq, &bq->irq_work, msecs_to_jiffies(20));
	}
	return 0;
}

static const struct dev_pm_ops bq2589x_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(bq2589x_suspend, bq2589x_resume)
};

static struct i2c_driver bq2589x_driver = {
	.probe = bq2589x_probe,
	.remove = bq2589x_remove,
	.id_table = bq2589x_id,
	.driver = {
		.name = "bq2589x_charger",
		.of_match_table = bq2589x_of_match,
		.pm = &bq2589x_pm_ops,
	},
};
module_i2c_driver(bq2589x_driver);

MODULE_DESCRIPTION("BQ25890H/SC89890H Charger Driver for RMX3630 (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
